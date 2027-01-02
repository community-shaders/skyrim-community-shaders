
#include "Features/ExtendedMaterials/TerrainVTPasses.h"

#include "Features/ExtendedMaterials/LodTerrain.h"
#include "Features/ExtendedMaterials/TerrainPages.h"
#include "Features/ExtendedMaterials/TerrainVT.h"
#include "Features/TerrainVariation.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "TruePBR.h"
#include "Utils/Zones.h"

#include <OpenRenderGraph/Runtime.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <DirectXTex.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>

namespace
{
	constexpr const char* kGroundClientId = "cs.emat.terrain-vt.ground";
	constexpr const char* kBakeClientId = "cs.emat.terrain-vt";
	constexpr const char* kFeedbackClientId = "cs.emat.terrain-vt.feedback";
	constexpr const char* kBakeShader = "ExtendedMaterials/TerrainVTLodBake.ps.hlsl";
	constexpr const char* kCompressShader = "ExtendedMaterials/TerrainVTCompress.cs.hlsl";
	constexpr const char* kFeedbackShader = "ExtendedMaterials/TerrainVTFeedback.cs.hlsl";
	constexpr std::int32_t kGroundOrder = 400;
	constexpr std::int32_t kBakeOrder = 400;
	constexpr std::int32_t kFeedbackOrder = 500;

	constexpr std::uint32_t kTile = TerrainVT::kTileTexels;
	constexpr std::uint32_t kSlices = TerrainVT::kSlices;
	constexpr std::uint32_t kMaxBakes = TerrainVTPasses::kMaxBakes;
	constexpr std::uint32_t kBlocks = kTile / 4;
	static_assert(kMaxBakes == TerrainVT::kMaxBakesPerFrame);
	static_assert(kSlices == 4, "the bake draws one target per slice and the encoder reads four scratch textures");
	// The pool: albedo, and normals and RMAOS as slices, all BC7. Height as BC4. The encoder writes the pool's slices, then the albedo, to
	// slices of one texture.
	constexpr std::uint32_t kPoolSlices = 2;        // with TruePBR land, else only the normals
	constexpr std::uint32_t kAlbedoBlockSlice = 2;  // Mirrors kAlbedoBlockSlice in TerrainVTCompress.cs.hlsl
	constexpr std::uint32_t kBlockSlices = 3;

	// The bake's gate: the draw of the LOD land, then the encoder.
	constexpr std::uint32_t kLodBakeEntry = 0;
	constexpr std::uint32_t kEncodeEntry = 1;
	// The feedback's gate: the clear, then the marking.
	constexpr std::uint32_t kClearEntry = 0;
	constexpr std::uint32_t kMarkEntry = 1;
	// TerrainVTFeedback.cs.hlsl: one thread per 8x8 pixel block, 8x8 threads a group, and ClearRequests' 64 threads.
	constexpr std::uint32_t kFeedbackGroupPixels = 64;
	constexpr std::uint32_t kClearGroups = (TerrainVT::kRequestUints + 63) / 64;

	// Upload staging: D3D12's placed footprint alignments, which Vulkan's are within.
	constexpr std::uint64_t kRowAlign = 256;
	constexpr std::uint64_t kOffsetAlign = 512;
	constexpr std::uint64_t Align(std::uint64_t a_value, std::uint64_t a_to) { return (a_value + a_to - 1) & ~(a_to - 1); }

	// TerrainVTLodBake.ps.hlsl's LodBakePage. The bake latch starts with one per instance.
	struct LodBakePage
	{
		std::array<float, 4> rect;    // xy: world minimum of the tile, border included; zw: its world size
		std::array<float, 4> origin;  // xy: the tile's first pixel in the row, zw: the row's size in pixels
	};
	static_assert(sizeof(LodBakePage) == 32);

	// In LOD_BAKE_RESOURCES order.
	struct LodBakeBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle palette, sampler;
		ShaderBindings::Latch pages;
		ShaderBindings::Handle lodData, lodConstants;
	};

	// In COMPRESS_RESOURCES order.
	struct CompressBlock
	{
		ShaderBindings::Handle scratch[kSlices];
		ShaderBindings::Handle blocks, heightBlocks;
		ShaderBindings::Handle land;
		ShaderBindings::Latch tiles;
	};

	// TerrainVTCompress.cs.hlsl's CompressTiles, in the bake latch after the pages.
	struct CompressTiles
	{
		std::uint32_t land = 0;  // bit t: LandTarget's layer t was drawn this frame
		std::uint32_t unused[3]{};
	};
	static_assert(sizeof(CompressTiles) == 16 && kMaxBakes <= 32);
	constexpr std::uint32_t kTilesOffset = ((kMaxBakes * 32 + 255) / 256) * 256;

	// In FEEDBACK_RESOURCES order.
	struct FeedbackBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle depth, requests, pageTable;
	};

	using UploadFrame = std::vector<std::shared_ptr<const TerrainVTPasses::Upload>>;

	using PoolFrame = std::vector<TerrainVTPasses::Bake>;
}

struct TerrainVTPasses::Impl
{
	RenderGraph::Programs::Fixed<RasterProgram> lodBake;
	RenderGraph::Programs::Fixed<ComputeProgram> compress, feedback, clearRequests;
	org::OwnedDescriptorBinding bakeSampler;

	// Declared on the display size (PoolRows). A new version holds no page: TerrainPages empties the table with the switch.
	RenderGraph::Frame::DeclaredTexture2D poolAlbedo, pool, poolHeight;
	std::unique_ptr<GraphResources::Texture2D> pageTable, lodData, palette, blocks, heightBlocks, land;
	std::array<std::unique_ptr<GraphResources::Texture2D>, kSlices> scratch;
	std::unique_ptr<GraphResources::StructuredBuffer> lodConstants, requests;

	std::shared_ptr<org::LatchBlock> bakeLatch;
	std::shared_ptr<RenderGraph::RunGate> bakeGate, feedbackGate;
	std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> groundSlots, tableSlots;
	std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> poolSlots;
	std::shared_ptr<org::RunReadback> readback;

	RenderGraph::Frame::DeclaredClient groundClient, bakeClient, feedbackClient;

	TerrainPages* pages = nullptr;

	// Render thread.
	bool feedbackOn = false;
	std::uint32_t lastStamp = 0;     // of the runs whose feedback ran
	std::uint32_t ignoredStamp = 0;  // readbacks up to this one name another world's pages
};

namespace
{
	using Impl = TerrainVTPasses::Impl;

	struct UploadBindings
	{
		org::ResourceBindingToken pageTable, lodData, palette, lodConstants;
	};

	struct UploadPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> slots;
	};

	/** @brief Copies a run's staged writes. An empty slot copies nothing. */
	class UploadPass final : public org::TypedRenderGraphPass<UploadPass, UploadPassFrame, UploadBindings>
	{
	public:
		UploadPass(const Impl& a_impl, bool a_table) :
			table(a_table), pageTable(a_impl.pageTable->Graph()), lodData(a_impl.lodData->Graph()), palette(a_impl.palette->Graph()),
			lodConstants(a_impl.lodConstants->Graph()), slots(a_table ? a_impl.tableSlots : a_impl.groundSlots) {}

		UploadBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			if (table)
				return { .pageTable = a_builder.CopyDestination(pageTable) };
			return { .lodData = a_builder.CopyDestination(lodData), .palette = a_builder.CopyDestination(palette), .lodConstants = a_builder.CopyDestination(lodConstants) };
		}

		// The slot is read when the run records, so the recording depends on nothing else.
		void Revision(std::vector<std::uint64_t>&) const {}

		UploadPassFrame Prepare(const UploadBindings&, const org::PassPrepareContext&) const { return { slots }; }

		// Record reads only its run's slot, so a late recording worker may call it.
		static constexpr bool kRecordOnWorker = true;

		static void Record(const UploadBindings& a_bindings, const UploadPassFrame& a_pass, org::PassRecordContext& a_recording)
		{
			const auto frame = a_pass.slots->Take(a_recording.Run());
			if (!frame)
				return;
			// The staging regions stay until this recording's GPU work retires.
			a_recording.Retain(frame);
			for (const auto& upload : *frame)
				RecordUpload(a_bindings, *upload, a_recording);
		}

	private:
		static void RecordUpload(const UploadBindings& a_bindings, const TerrainVTPasses::Upload& a_upload, org::PassRecordContext& a_recording)
		{
			auto& commands = a_recording.Commands();
			const auto buffer = a_upload.staging->buffer->GetAPIResource().GetHandle();
			const auto base = a_upload.staging->offset;
			for (const auto& copy : a_upload.copies) {
				const auto& token = copy.target == TerrainVTPasses::Target::PageTable ? a_bindings.pageTable :
				                    copy.target == TerrainVTPasses::Target::LodData   ? a_bindings.lodData :
				                                                                        a_bindings.palette;
				rhi::BufferTextureCopyFootprint footprint{};
				footprint.texture = a_recording.Resolve(token).GetHandle();
				footprint.buffer = buffer;
				footprint.mip = copy.mip;
				footprint.arraySlice = copy.slice;
				footprint.x = copy.x;
				footprint.y = copy.y;
				footprint.footprint = { base + copy.offset, copy.rowPitch, copy.width, copy.height, 1 };
				commands.CopyBufferToTexture(footprint);
			}
			if (a_upload.constantsBytes)
				commands.CopyBufferRegion(a_recording.Resolve(a_bindings.lodConstants).GetHandle(), 0, buffer, base + a_upload.constantsOffset, a_upload.constantsBytes);
		}

		bool table;
		std::shared_ptr<org::Resource> pageTable, lodData, palette, lodConstants;
		std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> slots;
	};

	struct PoolBindings
	{
		org::ResourceBindingToken blocks, heightBlocks, albedo, pool, height;
	};

	struct PoolPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
		std::uint32_t slices = 0;
	};

	/** @brief Copies each encoded page from the block row into its pool tile. An empty slot copies nothing. */
	class PoolCopyPass final : public org::TypedRenderGraphPass<PoolCopyPass, PoolPassFrame, PoolBindings>
	{
	public:
		explicit PoolCopyPass(const Impl& a_impl) :
			blocks(a_impl.blocks->Graph()), heightBlocks(a_impl.heightBlocks->Graph()), albedo(RenderGraph::AnchorPasses::TextureOf(*a_impl.poolAlbedo)),
			pool(RenderGraph::AnchorPasses::TextureOf(*a_impl.pool)), height(RenderGraph::AnchorPasses::TextureOf(*a_impl.poolHeight)), slots(a_impl.poolSlots), slices(a_impl.pool->Desc().ArraySize) {}

		PoolBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopySource(blocks), a_builder.CopySource(heightBlocks), a_builder.CopyDestination(albedo), a_builder.CopyDestination(pool), a_builder.CopyDestination(height) };
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		PoolPassFrame Prepare(const PoolBindings&, const org::PassPrepareContext&) const { return { slots, slices }; }

		static constexpr bool kRecordOnWorker = true;

		static void Record(const PoolBindings& a_bindings, const PoolPassFrame& a_pass, org::PassRecordContext& a_recording)
		{
			const auto frame = a_pass.slots->Take(a_recording.Run());
			if (!frame)
				return;
			auto& commands = a_recording.Commands();
			const auto source = a_recording.Resolve(a_bindings.blocks).GetHandle();
			const auto heightSource = a_recording.Resolve(a_bindings.heightBlocks).GetHandle();
			const auto target = a_recording.Resolve(a_bindings.pool).GetHandle();
			const auto albedo = a_recording.Resolve(a_bindings.albedo).GetHandle();
			const auto height = a_recording.Resolve(a_bindings.height).GetHandle();
			for (const auto& bake : *frame) {
				// A block texel holds the 4x4 texels it encodes: the source box is in blocks, the destination in texels.
				const auto copy = [&](rhi::ResourceHandle a_to, std::uint32_t a_toSlice, rhi::ResourceHandle a_from, std::uint32_t a_fromSlice) {
					commands.CopyTextureRegion({ .texture = a_to, .mip = 0, .arraySlice = a_toSlice, .x = bake.tileX * kTile, .y = bake.tileY * kTile },
						{ .texture = a_from, .mip = 0, .arraySlice = a_fromSlice, .x = bake.scratch * kBlocks, .y = 0, .width = kBlocks, .height = kBlocks });
				};
				copy(albedo, 0, source, kAlbedoBlockSlice);
				copy(height, 0, heightSource, 0);
				for (std::uint32_t slice = 0; slice < a_pass.slices; ++slice)
					copy(target, slice, source, slice);
			}
		}

	private:
		std::shared_ptr<org::Resource> blocks, heightBlocks;
		FrameAnchors::Texture albedo, pool, height;
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
		std::uint32_t slices;
	};

	void CommitBakes(Impl& a_impl)
	{
		DCLF_ZONE("CS.TerrainVT.Commit");
		const org::RunRef run = RenderGraph::RunGate::Current();
		auto work = a_impl.pages->TakeWork();
		a_impl.tableSlots->Store(run, work.uploads.empty() ? nullptr : std::make_shared<UploadFrame>(std::move(work.uploads)));
		const auto count = static_cast<std::uint32_t>(work.bakes.size());
		if (count > kMaxBakes)
			RenderGraph::Fatal(TerrainVTPasses::kName, std::format("a run bakes {} pages", count));
		if (!count) {
			a_impl.poolSlots->Store(run, nullptr);
			return;
		}
		std::array<LodBakePage, kMaxBakes> pages{};
		CompressTiles tiles;
		std::uint32_t used = 0, taken = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& bake = work.bakes[i];
			if (bake.scratch >= kMaxBakes || (taken >> bake.scratch) & 1)
				RenderGraph::Fatal(TerrainVTPasses::kName, std::format("a page takes scratch tile {}, which is past the row or another page's", bake.scratch));
			taken |= 1u << bake.scratch;
			pages[i] = { { bake.minX, bake.minY, bake.side, bake.side }, { static_cast<float>(bake.scratch * kTile), 0.0f, static_cast<float>(kTile * kMaxBakes), static_cast<float>(kTile) } };
			tiles.land |= bake.land ? 1u << bake.scratch : 0u;
			used = (std::max)(used, bake.scratch + 1);
		}
		a_impl.bakeLatch->Write(run, 0, std::as_bytes(std::span(pages)));
		a_impl.bakeLatch->WriteValue(run, kTilesOffset, tiles);
		a_impl.bakeGate->OpenDraw(kLodBakeEntry, 6, count);
		a_impl.bakeGate->OpenDispatch(kEncodeEntry, (kBlocks + 7) / 8, (kBlocks + 7) / 8, kSlices * used);
		a_impl.poolSlots->Store(run, std::make_shared<PoolFrame>(std::move(work.bakes)));
	}

	/**
	 * @brief The LOD terrain's uploads. Before the depth pass, because LOD land's vertices take their heights from this data and the
	 * depth and colour passes must place them alike.
	 */
	bool MakeGroundClient(Impl& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		AnchorPasses::Builder builder(FrameAnchors::Anchor::EarlyPrepass, kGroundClientId, kGroundOrder);
		const Impl* impl = &a_impl;
		builder.Add("upload", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UploadPass>(*impl, false); }, true);
		a_client.id = kGroundClientId;
		a_client.passes = builder.TakeOrFatal(TerrainVTPasses::kName);
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			impl->lodData->Register(a_graph);
			impl->palette->Register(a_graph);
			impl->lodConstants->Register(a_graph);
		};
		a_client.commit = [impl](const FrameAnchors::Point&) {
			auto uploads = impl->pages->TakeGround();
			impl->groundSlots->Store(RenderGraph::RunGate::Current(), uploads.empty() ? nullptr : std::make_shared<UploadFrame>(std::move(uploads)));
		};
		return true;
	}

	bool MakeBakeClient(Impl& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		using Bind = AnchorPasses::Bind;
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kBakeClientId, kBakeOrder, a_impl.bakeLatch, a_impl.bakeGate);
		const Impl* impl = &a_impl;
		builder.Add("upload", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UploadPass>(*impl, true); }, true);
		std::vector<AnchorPasses::PassResource> extra;
		for (std::uint32_t slice = 1; slice < kSlices; ++slice)
			extra.push_back(AnchorPasses::TextureOf(*a_impl.scratch[slice]));
		builder.Add(AnchorPasses::Draw{ .name = "lod-background",
			.program = a_impl.lodBake.Get(),
			.bindings = { Bind::Shared(), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.palette)), Bind::Handle(a_impl.bakeSampler.Index()), Bind::Latch(0),
				Bind::Srv(*a_impl.lodData), Bind::Srv(*a_impl.lodConstants) },
			.target = AnchorPasses::TextureOf(*a_impl.scratch[0]),
			.extraTargets = extra,
			.gate = kLodBakeEntry });
		builder.Add(AnchorPasses::Dispatch{ .name = "encode",
			.program = a_impl.compress.Get(),
			.bindings = { Bind::Srv(*a_impl.scratch[0]), Bind::Srv(*a_impl.scratch[1]), Bind::Srv(*a_impl.scratch[2]), Bind::Srv(*a_impl.scratch[3]),
				Bind::UavArray(AnchorPasses::TextureOf(*a_impl.blocks)), Bind::Uav(*a_impl.heightBlocks), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.land)), Bind::Latch(kTilesOffset) },
			.gate = kEncodeEntry });
		builder.Add("pool", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<PoolCopyPass>(*impl); }, true);

		a_client.id = kBakeClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(TerrainVTPasses::kName);
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			for (const auto* twin : { impl->poolAlbedo.Get(), impl->pool.Get(), impl->poolHeight.Get(), impl->pageTable.get(), impl->lodData.get(), impl->palette.get(), impl->blocks.get(),
					 impl->heightBlocks.get(), impl->land.get() })
				twin->Register(a_graph);
			for (const auto& twin : impl->scratch)
				twin->Register(a_graph);
			impl->lodConstants->Register(a_graph);
		};
		a_client.commit = [state = &a_impl](const FrameAnchors::Point&) { CommitBakes(*state); };
		return true;
	}

	/** @brief The pool's rows of tiles. A view asks for about 1300 pages at 1920x1080, and for more with its pixels. The rest is room for pages the camera returns to. */
	std::uint32_t PoolRows(const RenderGraph::Frame::Vars::Extent2D& a_display)
	{
		const double pixels = static_cast<double>(a_display.width) * a_display.height / (1920.0 * 1080.0);
		return std::clamp(static_cast<std::uint32_t>(std::ceil(pixels * 32.0 / 8.0)) * 8, TerrainVT::kTilesY / 2, TerrainVT::kTilesY);
	}

	/** @brief A pool texture of a_desc's format and slices, PoolRows tiles high. a_array: the shaders declare it as an array. */
	RenderGraph::Frame::DeclaredTexture2D DeclarePool(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, bool a_array = false)
	{
		using namespace RenderGraph::Frame;
		return DeclareTexture2D(a_name, DependsOn(Vars::DisplaySize()), [a_desc](const Inputs& a_in) {
				auto desc = a_desc;
				desc.Width = TerrainVT::kTilesX * kTile;
				desc.Height = PoolRows(a_in.Get(Vars::DisplaySize())) * kTile;
				return desc; }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .array = a_array });
	}

	bool MakeFeedbackClient(Impl& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		using Bind = AnchorPasses::Bind;
		const auto depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		if (!depth) {
			logger::error("[ORG] {}: the depth copy cannot be imported for the feedback", TerrainVTPasses::kName);
			return false;
		}
		AnchorPasses::Builder builder(FrameAnchors::Anchor::DeferredPasses, kFeedbackClientId, kFeedbackOrder, nullptr, a_impl.feedbackGate);
		const std::vector<Bind> bindings{ Bind::Shared(), Bind::Srv(depth), Bind::Uav(*a_impl.requests), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.pageTable)) };
		builder.Add(AnchorPasses::Dispatch{ .name = "clear", .program = a_impl.clearRequests.Get(), .bindings = bindings, .gate = kClearEntry });
		builder.Add(AnchorPasses::Dispatch{ .name = "mark", .program = a_impl.feedback.Get(), .bindings = bindings, .gate = kMarkEntry });
		std::string why;
		auto copy = a_impl.readback->BufferPass(0, a_impl.requests->Graph(), why);
		if (!copy) {
			logger::error("[ORG] {}: the feedback readback cannot be made: {}", TerrainVTPasses::kName, why);
			return false;
		}
		builder.Add("readback", FrameAnchors::PassKind::Copy, std::move(copy));

		a_client.id = kFeedbackClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(TerrainVTPasses::kName);
		const Impl* impl = &a_impl;
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			impl->requests->Register(a_graph);
			impl->pageTable->Register(a_graph);
		};
		a_client.commit = [&state = a_impl, depth](const FrameAnchors::Point&) {
			const std::uint32_t width = depth.Width(), height = depth.Height();
			// The copy runs either way. Without a commit it is never read.
			if (!state.feedbackOn || !width || !height)
				return;
			state.lastStamp = state.readback->Commit(RenderGraph::RunGate::Current());
			state.feedbackGate->OpenDispatch(kClearEntry, kClearGroups);
			state.feedbackGate->OpenDispatch(kMarkEntry, (width + kFeedbackGroupPixels - 1) / kFeedbackGroupPixels, (height + kFeedbackGroupPixels - 1) / kFeedbackGroupPixels);
			FrameAnchors::AfterSubmit([&state] { state.readback->Executed(); });
		};
		return true;
	}

	std::unique_ptr<GraphResources::Texture2D> MakeTexture(const D3D11_TEXTURE2D_DESC& a_desc, std::string a_name, GraphResources::Lifetime a_lifetime)
	{
		return std::make_unique<GraphResources::Texture2D>(a_desc, std::move(a_name),
			GraphResources::Options{ .lifetime = a_lifetime, .array = a_desc.ArraySize > 1 });
	}

	std::unique_ptr<GraphResources::StructuredBuffer> MakeBuffer(UINT a_count, UINT a_stride, UINT a_bind, const char* a_name, GraphResources::Lifetime a_lifetime)
	{
		const D3D11_BUFFER_DESC desc{ .ByteWidth = a_count * a_stride,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = a_bind,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = a_stride };
		return std::make_unique<GraphResources::StructuredBuffer>(desc, a_count, a_name, GraphResources::Options{ .lifetime = a_lifetime });
	}
}

void TerrainVTPasses::Setup(TerrainPages& a_pages)
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	next->pages = &a_pages;
	using Lifetime = GraphResources::Lifetime;

	const D3D11_TEXTURE2D_DESC base{ .MipLevels = 1, .ArraySize = 1, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	auto desc = base;
	desc.Format = DXGI_FORMAT_BC7_UNORM;
	next->poolAlbedo = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Albedo");
	desc.Format = DXGI_FORMAT_BC4_UNORM;
	next->poolHeight = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Height");
	desc.Format = DXGI_FORMAT_BC7_UNORM;
	// Legacy land's RMAOS is the same everywhere, which the shaders know.
	desc.ArraySize = globals::features::truePBR.pbrTextureSets.empty() ? 1 : kPoolSlices;
	next->pool = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Pool", true);

	desc = base;
	desc.Width = desc.Height = TerrainVT::kTableSize;
	desc.ArraySize = TerrainVT::kMips;
	desc.Format = DXGI_FORMAT_R32_UINT;
	next->pageTable = MakeTexture(desc, "ExtendedMaterials::TerrainVT::PageTable", Lifetime::Persistent);
	// No page is resident: every entry's valid bit is clear.
	next->pageTable->UploadZeros();

	desc = base;
	desc.Width = LodTerrain::kCells * LodTerrain::kSlotTexels;
	desc.Height = LodTerrain::kCells * LodTerrain::kSlotTexels + LodTerrain::kCells * 2;
	desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	next->lodData = MakeTexture(desc, "ExtendedMaterials::LodTerrain::Data", Lifetime::Persistent);
	{
		const auto texels = LodTerrain::UnloadedTexels(static_cast<std::size_t>(desc.Width) * desc.Height);
		const GraphResources::SubresourceData data{ texels.data(), desc.Width * 16, desc.Width * desc.Height * 16 };
		next->lodData->Upload(std::span(&data, 1));
	}

	desc = base;
	desc.Width = desc.Height = LodTerrain::kPaletteResolution;
	desc.MipLevels = LodTerrain::kPaletteMips;
	desc.ArraySize = LodTerrain::kPaletteSize * LodTerrain::kPaletteLayers;
	desc.Format = LodTerrain::kPaletteFormat;
	next->palette = MakeTexture(desc, "ExtendedMaterials::LodTerrain::Palette", Lifetime::Persistent);

	// One row of tiles per slice: the bake draws each page into tile i at x = 144 i, the encoder reads them all at once.
	desc = base;
	desc.Width = kTile * kMaxBakes;
	desc.Height = kTile;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	for (std::uint32_t slice = 0; slice < kSlices; ++slice)
		next->scratch[slice] = MakeTexture(desc, std::format("ExtendedMaterials::TerrainVT::Scratch{}", slice), Lifetime::Transient);

	desc = base;
	desc.Width = kBlocks * kMaxBakes;
	desc.Height = kBlocks;
	desc.ArraySize = kBlockSlices;
	desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	next->blocks = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Blocks", Lifetime::Transient);
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32G32_UINT;
	next->heightBlocks = MakeTexture(desc, "ExtendedMaterials::TerrainVT::HeightBlocks", Lifetime::Transient);

	desc = base;
	desc.Width = desc.Height = kTile;
	desc.ArraySize = kMaxBakes;
	desc.Format = kLandFormat;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	next->land = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Land", Lifetime::Persistent);

	static_assert(sizeof(LodTerrain::WindowCB) % 16 == 0);
	next->lodConstants = MakeBuffer(sizeof(LodTerrain::WindowCB) / 16, 16, D3D11_BIND_SHADER_RESOURCE, "ExtendedMaterials::LodTerrain::Constants", Lifetime::Persistent);
	next->requests = MakeBuffer(TerrainVT::kRequestUints, 4, D3D11_BIND_UNORDERED_ACCESS, "ExtendedMaterials::TerrainVT::Requests", Lifetime::Transient);

	RasterProgram::Desc lodBake{ .pixelSource = kBakeShader,
		.pixelEntry = L"TerrainVTLodBakePS",
		.vertexSource = kBakeShader,
		.vertexEntry = L"TerrainVTLodBakeVS",
		.languageVersion = L"2018",
		.constantWords = ShaderBindings::Words<LodBakeBlock>(),
		.targets = std::vector<RasterProgram::Target>(kSlices, { .format = rhi::Format::R8G8B8A8_UNorm }) };
	// As loaded land samples its layers, so LOD land does not show their tiling.
	if (globals::features::terrainVariation.loaded)
		lodBake.defines = { { L"TERRAIN_VARIATION", L"" } };
	next->lodBake = RenderGraph::Programs::Queue("ExtendedMaterials", std::move(lodBake));
	next->compress = RenderGraph::Programs::Queue("ExtendedMaterials", ComputeProgram::Desc{ .source = kCompressShader, .constantWords = ShaderBindings::Words<CompressBlock>() });
	next->feedback = RenderGraph::Programs::Queue("ExtendedMaterials", ComputeProgram::Desc{ .source = kFeedbackShader, .constantWords = ShaderBindings::Words<FeedbackBlock>() });
	next->clearRequests = RenderGraph::Programs::Queue("ExtendedMaterials",
		ComputeProgram::Desc{ .source = kFeedbackShader, .entry = L"ClearRequests", .constantWords = ShaderBindings::Words<FeedbackBlock>() });

	next->bakeSampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap);

	next->bakeLatch = RenderGraph::MakeLatch("ExtendedMaterials::TerrainVT::BakeLatch", kTilesOffset + static_cast<std::uint32_t>(sizeof(CompressTiles)));
	next->bakeGate = RenderGraph::RunGate::Create("ExtendedMaterials::TerrainVT::BakeGate", 2);
	next->feedbackGate = RenderGraph::RunGate::Create("ExtendedMaterials::TerrainVT::FeedbackGate", 2);
	next->groundSlots = std::make_shared<const RenderGraph::RunSlots<UploadFrame>>();
	next->tableSlots = std::make_shared<const RenderGraph::RunSlots<UploadFrame>>();
	next->poolSlots = std::make_shared<const RenderGraph::RunSlots<PoolFrame>>();
	next->readback = org::RunReadback::Create("ExtendedMaterials::TerrainVT::Feedback", { TerrainVT::kRequestUints * 4u }, RenderGraph::FatalHandler(kName));

	PublishedResources::Publish(kPageTableId, *next->pageTable);
	PublishedResources::Publish(kPoolId, *next->pool);
	PublishedResources::Publish(kAlbedoId, *next->poolAlbedo);
	PublishedResources::Publish(kHeightId, *next->poolHeight);
	PublishedResources::Publish(kLodDataId, *next->lodData);
	PublishedResources::Publish(kLodConstantsId, *next->lodConstants);

	using namespace RenderGraph::Frame;
	const auto declare = [weak = std::weak_ptr(next)](const char* a_id, bool (*a_make)(Impl&, FrameAnchors::ClientDesc&)) {
		return DeclareClient<bool>(
			a_id, {}, [](const Inputs&) -> std::optional<bool> { return true; },
			[weak, a_make](const bool&, FrameAnchors::ClientDesc& a_client) {
				const auto state = weak.lock();
				return state && a_make(*state, a_client);
			});
	};
	next->groundClient = declare(kGroundClientId, &MakeGroundClient);
	next->bakeClient = declare(kBakeClientId, &MakeBakeClient);
	next->feedbackClient = declare(kFeedbackClientId, &MakeFeedbackClient);
	impl = next;
	logger::info("[ORG] {}: pages bake on the render graph ({} at Prepass, {} at DeferredPasses), up to {} a frame, into {} tiles{}", kName, kBakeClientId,
		kFeedbackClientId, kMaxBakes, TerrainVT::kTilesX * TileRows(), impl->pool->Desc().ArraySize == kPoolSlices ? " with RMAOS" : "");
}

std::uint32_t TerrainVTPasses::TileRows() const
{
	return impl->pool->Desc().Height / kTile;
}

std::uint32_t* TerrainVTPasses::Upload::TableEntry(std::uint32_t a_mip, std::uint32_t a_x, std::uint32_t a_y) const
{
	for (const auto& copy : copies)
		if (copy.target == Target::PageTable && copy.slice == a_mip)
			return reinterpret_cast<std::uint32_t*>(staging->mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * a_y) + a_x;
	return nullptr;
}

std::uint64_t TerrainVTPasses::Writes::Place(std::uint64_t a_bytes)
{
	if (!open) {
		open = std::make_shared<Upload>();
		used = 0;
		open->staging = TakeReserved(a_bytes);
	}
	const std::uint64_t offset = Align(used, kOffsetAlign);
	if (!open->staging || open->staging->size < offset + a_bytes) {
		auto larger = RenderGraph::AcquireStaging(kName, (std::max)(offset + a_bytes, 2 * used));
		if (used)
			std::memcpy(larger->mapped, open->staging->mapped, used);
		open->staging = std::move(larger);
	}
	used = offset + a_bytes;
	return offset;
}

void TerrainVTPasses::Writes::WriteTexture(Target a_target, std::uint32_t a_mip, std::uint32_t a_slice, const D3D11_BOX* a_box, const void* a_bytes, std::uint32_t a_rowPitch)
{
	const auto& state = *TerrainVTPasses::Get().impl;
	const auto& texture = a_target == Target::PageTable ? state.pageTable : a_target == Target::LodData ? state.lodData :
	                                                                                                      state.palette;
	const auto& desc = texture->Desc();
	Upload::Copy copy{ .target = a_target, .mip = a_mip, .slice = a_slice, .width = (std::max)(desc.Width >> a_mip, 1u), .height = (std::max)(desc.Height >> a_mip, 1u) };
	if (a_slice >= desc.ArraySize)
		RenderGraph::Fatal(kName, std::format("a write names slice {} of {}", a_slice, desc.ArraySize));
	if (a_box) {
		if (a_box->right > copy.width || a_box->bottom > copy.height || a_box->left >= a_box->right || a_box->top >= a_box->bottom)
			RenderGraph::Fatal(kName, "a write's box is outside its subresource");
		copy.x = a_box->left;
		copy.y = a_box->top;
		copy.width = a_box->right - a_box->left;
		copy.height = a_box->bottom - a_box->top;
	}
	// A block-compressed mip below a block still copies a whole one.
	const std::uint32_t block = DirectX::IsCompressed(desc.Format) ? 4 : 1;
	copy.width = static_cast<std::uint32_t>(Align(copy.width, block));
	copy.height = static_cast<std::uint32_t>(Align(copy.height, block));
	const auto rows = copy.height / block;
	const auto rowBytes = static_cast<std::uint32_t>(copy.width * DirectX::BitsPerPixel(desc.Format) * block / 8);
	copy.rowPitch = static_cast<std::uint32_t>(Align(rowBytes, kRowAlign));
	copy.offset = Place(static_cast<std::uint64_t>(copy.rowPitch) * rows);
	const auto* source = static_cast<const std::byte*>(a_bytes);
	for (std::uint32_t y = 0; y < rows; ++y)
		std::memcpy(open->staging->mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * y, source + static_cast<std::size_t>(a_rowPitch) * y, rowBytes);
	open->copies.push_back(copy);
}

void TerrainVTPasses::Writes::WriteLodConstants(std::span<const std::byte> a_bytes)
{
	if (std::ranges::equal(constants, a_bytes))
		return;
	constants.assign(a_bytes.begin(), a_bytes.end());
	if (!open || !open->constantsBytes) {
		const auto offset = Place(a_bytes.size());
		open->constantsOffset = offset;
		open->constantsBytes = static_cast<std::uint32_t>(a_bytes.size());
	}
	std::memcpy(open->staging->mapped + open->constantsOffset, a_bytes.data(), a_bytes.size());
}

void TerrainVTPasses::Writes::Reserve(std::uint64_t a_bytes, std::uint32_t a_count)
{
	for (std::uint32_t i = 0; i < a_count; ++i)
		reserved.push_back({ RenderGraph::AcquireStaging(kName, a_bytes), std::make_shared<std::atomic<bool>>(false) });
}

bool TerrainVTPasses::Writes::CanStage() const
{
	return std::ranges::any_of(reserved, [](const Reserved& a_region) { return !a_region.busy->load(std::memory_order_acquire); });
}

RenderGraph::Staging TerrainVTPasses::Writes::TakeReserved(std::uint64_t a_bytes)
{
	for (const auto& [region, busy] : reserved) {
		if (region->size < a_bytes || busy->load(std::memory_order_acquire))
			continue;
		busy->store(true, std::memory_order_relaxed);
		// Its last holder is the recording that reads it. A submission may still be queued then, so the region is free only once the
		// arena's GPU frontier has passed.
		return { region.get(), [busy, region](const org::FrameArena::Region*) {
					std::shared_ptr<const void> done(busy.get(), [busy](const void*) { busy->store(false, std::memory_order_release); });
					if (auto* runtime = org::Runtime::Current(); runtime && runtime->Arena())
						runtime->Arena()->ReleaseAfterGpu(std::move(done));
				} };
	}
	return nullptr;
}

const GraphResources::Texture2D* TerrainVTPasses::LandTarget() const
{
	return impl ? impl->land.get() : nullptr;
}

void TerrainVTPasses::SetFeedback(bool a_on)
{
	impl->feedbackOn = a_on;
}

void TerrainVTPasses::DropFeedback()
{
	impl->ignoredStamp = impl->lastStamp;
}

std::vector<std::uint32_t> TerrainVTPasses::TakeFeedback()
{
	std::uint32_t stamp = 0;
	const auto bytes = impl->readback->Take(0, &stamp);
	if (bytes.size() < TerrainVT::kRequestUints * sizeof(std::uint32_t) || stamp <= impl->ignoredStamp)
		return {};
	std::vector<std::uint32_t> words(TerrainVT::kRequestUints);
	std::memcpy(words.data(), bytes.data(), words.size() * sizeof(std::uint32_t));
	return words;
}

TerrainVTPasses::TerrainVTPasses() = default;
TerrainVTPasses::~TerrainVTPasses() = default;
