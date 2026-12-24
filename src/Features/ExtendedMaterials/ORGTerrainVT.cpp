// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/ExtendedMaterials/ORGTerrainVT.h"

#include "Features/ExtendedMaterials/LodTerrain.h"
#include "Features/ExtendedMaterials/TerrainVT.h"
#include "Features/TerrainVariation.h"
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
#include "Snapshot/Holders.h"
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
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <set>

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
	constexpr std::uint32_t kMaxBakes = ORGTerrainVT::kMaxBakes;
	constexpr std::uint32_t kBlocks = kTile / 4;
	static_assert(kMaxBakes == TerrainVT::kMaxBakesPerFrame);
	static_assert(kSlices == 4, "the bake draws one target per slice and the encoder reads four scratch textures");
	// The pool: albedo as BC1, its alpha a layer's coverage, which is all or nothing. Normals and RMAOS as BC3 slices. Height as BC4.
	// The encoder writes the BC3 blocks to one texture and the 8-byte ones to another, in these slices.
	constexpr std::uint32_t kAlbedoSmallSlice = 0;
	constexpr std::uint32_t kHeightSmallSlice = 1;
	constexpr std::uint32_t kPoolSlices = 2;  // with TruePBR land, else only the normals

	// The bake's gate: one draw entry per page, then the encoder.
	constexpr std::uint32_t kEncodeEntry = kMaxBakes;
	constexpr std::uint32_t kBakeEntries = kMaxBakes + 1;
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

	// TerrainVTLodBake.ps.hlsl's LodBakePage.
	struct LodBakePage
	{
		std::array<float, 4> rect;    // xy: world minimum of the tile, border included; zw: its world size
		std::array<float, 4> origin;  // xy: the tile's first pixel in the row
	};
	static_assert(sizeof(LodBakePage) == 32);

	// In LOD_BAKE_RESOURCES order.
	struct LodBakeBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle palette, sampler;
		ShaderBindings::Latch page;
		ShaderBindings::Handle lodData, lodConstants;
	};

	// In COMPRESS_RESOURCES order.
	struct CompressBlock
	{
		ShaderBindings::Handle scratch[kSlices];
		ShaderBindings::Handle blocks, smallBlocks;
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

	/** @brief The uploads of a run, in order. */
	struct UploadFrame
	{
		std::vector<std::shared_ptr<const ORGTerrainVT::Upload>> uploads;
	};

	/** @brief A run's pool copies: the pages its encoder wrote, in tile order. */
	struct PoolFrame
	{
		std::vector<ORGTerrainVT::Bake> bakes;
	};
}

struct ORGTerrainVT::Impl
{
	RenderGraph::Programs::Fixed<RasterProgram> lodBake;
	RenderGraph::Programs::Fixed<ComputeProgram> compress, feedback, clearRequests;
	org::OwnedDescriptorBinding bakeSampler;

	// Declared on the display size (PoolRows). A new version holds no page: TerrainPages empties the table with the switch.
	RenderGraph::Frame::DeclaredTexture2D poolAlbedo, pool, poolHeight;
	std::unique_ptr<GraphResources::Texture2D> pageTable, lodData, palette, blocks, smallBlocks, land;
	std::array<std::unique_ptr<GraphResources::Texture2D>, kSlices> scratch;
	std::unique_ptr<GraphResources::StructuredBuffer> lodConstants, requests;

	std::shared_ptr<org::LatchBlock> bakeLatch, feedbackLatch;
	std::shared_ptr<RenderGraph::RunGate> bakeGate, feedbackGate;
	std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> groundSlots, tableSlots;
	std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> poolSlots;
	std::shared_ptr<org::RunReadback> readback;

	RenderGraph::Frame::DeclaredClient groundClient, bakeClient, feedbackClient;

	// Render thread.
	GroundSource ground = nullptr;
	WorkSource source = nullptr;
	bool feedbackOn = false;

	// Render thread. Stamps of the runs whose feedback ran, and the first stamp a readback may come from.
	std::set<std::uint32_t> feedbackStamps;
	std::uint32_t lastStamp = 0;
	std::uint32_t firstStamp = 0;

	// Render thread. The health line's window (SetFeedback): frames with land, and the pages and readbacks in them.
	std::uint32_t windowFrames = 0, windowPages = 0, windowLandPages = 0, windowReadbacks = 0, windowMarks = 0, windowReads = 0;
	// The last readback's header: the camera's mip-0 page, as the mark pass saw it.
	std::array<std::int32_t, 2> cameraPage{};
	std::uint64_t totalPages = 0, totalLandPages = 0;
};

namespace
{
	using Impl = ORGTerrainVT::Impl;

	/** @brief The holder row's count: the persistent textures and buffers, which live for the process once set up. */
	std::atomic<std::uint64_t> g_graphBytes{ 0 };

	Snapshot::Holders::Count GraphTextureCount()
	{
		const auto bytes = g_graphBytes.load(std::memory_order_relaxed);
		return { .items = bytes ? 1u : 0u, .bytes = bytes };
	}

	[[maybe_unused]] const bool g_graphHolders = Snapshot::Holders::Register({ .name = "ExtendedMaterials.TerrainVT.Graph",
		.bound = Snapshot::Holders::Bound::Process,
		.side = Snapshot::Holders::Side::Any,
		.count = &GraphTextureCount,
		.limit = "fixed",
		.maxItems = 1,
		.holds = "the terrain virtual texture's pools, page table and land target, and LOD terrain's data, palette and constants on the render graph" });

	struct UploadBindings
	{
		org::ResourceBindingToken pageTable, lodData, palette, lodConstants;
	};

	struct UploadPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> slots;
	};

	/** @brief Copies a run's staged writes: into the LOD data, the palette and the constants, or into the page table. An empty slot copies nothing. */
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
			return { .lodData = a_builder.CopyDestination(lodData), .palette = a_builder.CopyDestination(palette),
				.lodConstants = a_builder.CopyDestination(lodConstants) };
		}

		// The slot is read when the run records, so the recording depends on nothing else.
		void Revision(std::vector<std::uint64_t>&) const {}

		UploadPassFrame Prepare(const UploadBindings&, const org::PassPrepareContext&) const { return { slots }; }

		// A late recording worker may record it: Record reads only its run's slot.
		static constexpr bool kRecordOnWorker = true;

		static void Record(const UploadBindings& a_bindings, const UploadPassFrame& a_pass, org::PassRecordContext& a_recording)
		{
			const auto frame = a_pass.slots->Take(a_recording.Run());
			if (!frame)
				return;
			// The staging regions stay until this recording's GPU work retires.
			a_recording.Retain(frame);
			for (const auto& upload : frame->uploads)
				RecordUpload(a_bindings, *upload, a_recording);
		}

	private:
		static void RecordUpload(const UploadBindings& a_bindings, const ORGTerrainVT::Upload& a_upload, org::PassRecordContext& a_recording)
		{
			auto& commands = a_recording.Commands();
			const auto buffer = a_upload.staging->buffer->GetAPIResource().GetHandle();
			const auto base = a_upload.staging->offset;
			for (const auto& copy : a_upload.copies) {
				const auto& token = copy.target == ORGTerrainVT::Target::PageTable ? a_bindings.pageTable :
				                    copy.target == ORGTerrainVT::Target::LodData   ? a_bindings.lodData :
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
		org::ResourceBindingToken blocks, smallBlocks, albedo, pool, height;
	};

	struct PoolPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
		std::uint32_t slices = 0;
	};

	/** @brief Copies each encoded page from the block row into its pool tile, one copy per slice. An empty slot copies nothing. */
	class PoolCopyPass final : public org::TypedRenderGraphPass<PoolCopyPass, PoolPassFrame, PoolBindings>
	{
	public:
		explicit PoolCopyPass(const Impl& a_impl) :
			blocks(a_impl.blocks->Graph()), smallBlocks(a_impl.smallBlocks->Graph()), albedo(RenderGraph::AnchorPasses::TextureOf(*a_impl.poolAlbedo)),
			pool(RenderGraph::AnchorPasses::TextureOf(*a_impl.pool)), height(RenderGraph::AnchorPasses::TextureOf(*a_impl.poolHeight)), slots(a_impl.poolSlots), slices(a_impl.pool->Desc().ArraySize) {}

		PoolBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopySource(blocks), a_builder.CopySource(smallBlocks), a_builder.CopyDestination(albedo), a_builder.CopyDestination(pool), a_builder.CopyDestination(height) };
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
			const auto smallSource = a_recording.Resolve(a_bindings.smallBlocks).GetHandle();
			const auto target = a_recording.Resolve(a_bindings.pool).GetHandle();
			const auto albedo = a_recording.Resolve(a_bindings.albedo).GetHandle();
			const auto height = a_recording.Resolve(a_bindings.height).GetHandle();
			for (const auto& bake : frame->bakes) {
				// A block texel holds the 4x4 texels it encodes: the source box is in blocks, the destination in texels.
				const auto copy = [&](rhi::ResourceHandle a_to, std::uint32_t a_toSlice, rhi::ResourceHandle a_from, std::uint32_t a_fromSlice) {
					commands.CopyTextureRegion({ .texture = a_to, .mip = 0, .arraySlice = a_toSlice, .x = bake.tileX * kTile, .y = bake.tileY * kTile },
						{ .texture = a_from, .mip = 0, .arraySlice = a_fromSlice, .x = bake.scratch * kBlocks, .y = 0, .width = kBlocks, .height = kBlocks });
				};
				copy(albedo, 0, smallSource, kAlbedoSmallSlice);
				copy(height, 0, smallSource, kHeightSmallSlice);
				for (std::uint32_t slice = 0; slice < a_pass.slices; ++slice)
					copy(target, slice, source, slice);
			}
		}

	private:
		std::shared_ptr<org::Resource> blocks, smallBlocks;
		FrameAnchors::Texture albedo, pool, height;
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
		std::uint32_t slices;
	};

	/** @brief This run's uploads, its pages' latch regions and gate entries, and its pool copies. */
	void CommitBakes(Impl& a_impl)
	{
		DCLF_ZONE("CS.TerrainVT.Commit");
		const org::RunRef run = RenderGraph::RunGate::Current();
		auto work = a_impl.source ? a_impl.source() : ORGTerrainVT::Work{};
		a_impl.tableSlots->Store(run, work.uploads.empty() ? nullptr : std::make_shared<UploadFrame>(std::move(work.uploads)));
		const auto count = static_cast<std::uint32_t>(work.bakes.size());
		if (count > kMaxBakes)
			RenderGraph::Fatal(ORGTerrainVT::kName, std::format("a run bakes {} pages", count));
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
				RenderGraph::Fatal(ORGTerrainVT::kName, std::format("a page takes scratch tile {}, which is past the row or another page's", bake.scratch));
			taken |= 1u << bake.scratch;
			pages[bake.scratch] = { { bake.minX, bake.minY, bake.side, bake.side }, { static_cast<float>(bake.scratch * kTile), 0.0f, 0.0f, 0.0f } };
			a_impl.bakeGate->OpenDraw(bake.scratch);
			tiles.land |= bake.land ? 1u << bake.scratch : 0u;
			a_impl.windowLandPages += bake.land ? 1 : 0;
			used = (std::max)(used, bake.scratch + 1);
		}
		a_impl.bakeLatch->Write(run, 0, std::as_bytes(std::span(pages)));
		a_impl.bakeLatch->WriteValue(run, kTilesOffset, tiles);
		a_impl.bakeGate->OpenDispatch(kEncodeEntry, (kBlocks + 7) / 8, (kBlocks + 7) / 8, kSlices * used);
		a_impl.windowPages += count;
		a_impl.totalPages += count;
		a_impl.totalLandPages += std::popcount(tiles.land);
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
		a_client.passes = builder.TakeOrFatal(ORGTerrainVT::kName);
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			impl->lodData->Register(a_graph);
			impl->palette->Register(a_graph);
			impl->lodConstants->Register(a_graph);
		};
		a_client.commit = [impl](const FrameAnchors::Point&) {
			auto uploads = impl->ground ? impl->ground() : std::vector<std::shared_ptr<const ORGTerrainVT::Upload>>{};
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
		std::vector<FrameAnchors::Texture> extra;
		for (std::uint32_t slice = 1; slice < kSlices; ++slice)
			extra.push_back(AnchorPasses::TextureOf(*a_impl.scratch[slice]));
		for (std::uint32_t i = 0; i < kMaxBakes; ++i) {
			builder.Add(AnchorPasses::Draw{ .name = std::format("lod-background.{}", i),
				.program = a_impl.lodBake.Get(),
				.bindings = { Bind::Shared(), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.palette)), Bind::Handle(a_impl.bakeSampler.Index()),
					Bind::Latch(i * static_cast<std::uint32_t>(sizeof(LodBakePage))), Bind::Srv(*a_impl.lodData), Bind::Srv(*a_impl.lodConstants) },
				.target = AnchorPasses::TextureOf(*a_impl.scratch[0]),
				.extraTargets = extra,
				.viewport = { .x = i * kTile, .y = 0, .width = kTile, .height = kTile },
				.gate = i });
		}
		builder.Add(AnchorPasses::Dispatch{ .name = "encode",
			.program = a_impl.compress.Get(),
			.bindings = { Bind::Srv(*a_impl.scratch[0]), Bind::Srv(*a_impl.scratch[1]), Bind::Srv(*a_impl.scratch[2]), Bind::Srv(*a_impl.scratch[3]),
				Bind::UavArray(AnchorPasses::TextureOf(*a_impl.blocks)), Bind::UavArray(AnchorPasses::TextureOf(*a_impl.smallBlocks)), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.land)), Bind::Latch(kTilesOffset) },
			.gate = kEncodeEntry });
		builder.Add("pool", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<PoolCopyPass>(*impl); }, true);

		a_client.id = kBakeClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(ORGTerrainVT::kName);
		a_client.gates = { a_impl.bakeGate };
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			for (const auto* twin : { impl->poolAlbedo.Get(), impl->pool.Get(), impl->poolHeight.Get(), impl->pageTable.get(), impl->lodData.get(), impl->palette.get(), impl->blocks.get(),
					 impl->smallBlocks.get(), impl->land.get() })
				twin->Register(a_graph);
			for (const auto& twin : impl->scratch)
				twin->Register(a_graph);
			impl->lodConstants->Register(a_graph);
		};
		auto* mutableImpl = &a_impl;
		a_client.commit = [mutableImpl](const FrameAnchors::Point&) { CommitBakes(*mutableImpl); };
		return true;
	}

	/** @brief The pool's rows of tiles for a display. A view asks for about 1300 pages at 1920x1080, and for more with its pixels. The rest is room for pages the camera returns to. */
	std::uint32_t PoolRows(const RenderGraph::Frame::Vars::Extent2D& a_display)
	{
		const double pixels = static_cast<double>(a_display.width) * a_display.height / (1920.0 * 1080.0);
		return std::clamp(static_cast<std::uint32_t>(std::ceil(pixels * 32.0 / 8.0)) * 8, TerrainVT::kTilesY / 2, TerrainVT::kTilesY);
	}

	/** @brief A pool texture of a_desc's format and slices, PoolRows tiles high. */
	RenderGraph::Frame::DeclaredTexture2D DeclarePool(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name)
	{
		using namespace RenderGraph::Frame;
		auto texture = DeclareTexture2D(a_name, DependsOn(Vars::DisplaySize()),
			[a_desc](const Inputs& a_in) {
				auto desc = a_desc;
				desc.Width = TerrainVT::kTilesX * kTile;
				desc.Height = PoolRows(a_in.Get(Vars::DisplaySize())) * kTile;
				return desc;
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .array = a_desc.ArraySize > 1 });
		if (!texture || !texture->Graph())
			RenderGraph::Fatal(ORGTerrainVT::kName, std::format("{} could not be made", a_name));
		return texture;
	}

	/** @brief Notes the lasting textures' bytes for the holder row. */
	std::uint64_t NoteGraphBytes(const Impl& a_impl)
	{
		std::uint64_t bytes = 0;
		for (const GraphResources::Texture2D* twin : { a_impl.poolAlbedo.Get(), a_impl.pool.Get(), a_impl.poolHeight.Get(), a_impl.pageTable.get(), a_impl.lodData.get(), a_impl.palette.get(),
				 a_impl.land.get() }) {
			const auto& d = twin->Desc();
			for (UINT mip = 0; mip < d.MipLevels; ++mip) {
				std::size_t row = 0, slice = 0;
				DirectX::ComputePitch(d.Format, (std::max)(d.Width >> mip, 1u), (std::max)(d.Height >> mip, 1u), row, slice);
				bytes += slice * d.ArraySize;
			}
		}
		g_graphBytes.store(bytes + sizeof(LodTerrain::WindowCB), std::memory_order_relaxed);
		return bytes;
	}

	bool MakeFeedbackClient(Impl& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		using Bind = AnchorPasses::Bind;
		const auto depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		if (!depth) {
			logger::error("[ORG] {}: the depth copy cannot be imported for the feedback", ORGTerrainVT::kName);
			return false;
		}
		AnchorPasses::Builder builder(FrameAnchors::Anchor::DeferredPasses, kFeedbackClientId, kFeedbackOrder, a_impl.feedbackLatch, a_impl.feedbackGate);
		const std::vector<Bind> bindings{ Bind::Shared(), Bind::Srv(depth), Bind::Uav(*a_impl.requests), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.pageTable)) };
		builder.Add(AnchorPasses::Dispatch{ .name = "clear", .program = a_impl.clearRequests.Get(), .bindings = bindings, .gate = kClearEntry });
		builder.Add(AnchorPasses::Dispatch{ .name = "mark", .program = a_impl.feedback.Get(), .bindings = bindings, .gate = kMarkEntry });
		a_impl.readback->Bind(a_impl.feedbackLatch, 0);
		std::string why;
		auto copy = a_impl.readback->BufferPass(0, a_impl.requests->Graph(), why);
		if (!copy) {
			logger::error("[ORG] {}: the feedback readback cannot be made: {}", ORGTerrainVT::kName, why);
			return false;
		}
		builder.Add("readback", FrameAnchors::PassKind::Copy, std::move(copy));

		a_client.id = kFeedbackClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(ORGTerrainVT::kName);
		a_client.gates = { a_impl.feedbackGate };
		const Impl* impl = &a_impl;
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			impl->requests->Register(a_graph);
			impl->pageTable->Register(a_graph);
		};
		auto* mutableImpl = &a_impl;
		a_client.commit = [mutableImpl, depth](const FrameAnchors::Point&) {
			auto& state = *mutableImpl;
			const org::RunRef run = RenderGraph::RunGate::Current();
			const org::RunReadback::Stamp stamp{ .value = state.readback->Commit(run) };
			state.feedbackLatch->WriteValue(run, 0, stamp);
			const std::uint32_t width = depth.Width(), height = depth.Height();
			if (!state.feedbackOn || !width || !height)
				return;
			state.feedbackGate->OpenDispatch(kClearEntry, kClearGroups);
			state.feedbackGate->OpenDispatch(kMarkEntry, (width + kFeedbackGroupPixels - 1) / kFeedbackGroupPixels, (height + kFeedbackGroupPixels - 1) / kFeedbackGroupPixels);
			state.lastStamp = stamp.value;
			state.feedbackStamps.insert(stamp.value);
		};
		a_client.executed = [mutableImpl](const FrameAnchors::Point&) { mutableImpl->readback->Executed(); };
		return true;
	}

	std::unique_ptr<GraphResources::Texture2D> MakeTexture(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, GraphResources::Lifetime a_lifetime)
	{
		auto texture = std::make_unique<GraphResources::Texture2D>(a_desc, a_name,
			GraphResources::Options{ .lifetime = a_lifetime, .array = a_desc.ArraySize > 1 });
		if (!texture->Graph())
			RenderGraph::Fatal(ORGTerrainVT::kName, std::format("{} could not be made", a_name));
		return texture;
	}

	std::unique_ptr<GraphResources::StructuredBuffer> MakeBuffer(UINT a_count, UINT a_stride, UINT a_bind, const char* a_name, GraphResources::Lifetime a_lifetime)
	{
		const D3D11_BUFFER_DESC desc{ .ByteWidth = a_count * a_stride,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = a_bind,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = a_stride };
		auto buffer = std::make_unique<GraphResources::StructuredBuffer>(desc, a_count, a_name, GraphResources::Options{ .lifetime = a_lifetime });
		if (!buffer->Graph())
			RenderGraph::Fatal(ORGTerrainVT::kName, std::format("{} could not be made", a_name));
		return buffer;
	}
}

void ORGTerrainVT::Setup()
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	using Lifetime = GraphResources::Lifetime;

	const D3D11_TEXTURE2D_DESC base{ .MipLevels = 1, .ArraySize = 1, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	auto desc = base;
	desc.Format = DXGI_FORMAT_BC1_UNORM;
	next->poolAlbedo = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Albedo");
	desc.Format = DXGI_FORMAT_BC4_UNORM;
	next->poolHeight = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Height");
	desc.Format = DXGI_FORMAT_BC3_UNORM;
	// Legacy land's RMAOS is the same everywhere, which the shaders know.
	desc.ArraySize = globals::features::truePBR.pbrTextureSets.empty() ? 1 : kPoolSlices;
	next->pool = DeclarePool(desc, "ExtendedMaterials::TerrainVT::Pool");

	desc = base;
	desc.Width = desc.Height = TerrainVT::kTableSize;
	desc.ArraySize = TerrainVT::kMips;
	desc.Format = DXGI_FORMAT_R32_UINT;
	next->pageTable = MakeTexture(desc, "ExtendedMaterials::TerrainVT::PageTable", Lifetime::Persistent);
	{
		// No page is resident: every entry's valid bit is clear.
		const std::vector<std::uint32_t> zeros(TerrainVT::kTableSize * TerrainVT::kTableSize, 0u);
		const GraphResources::SubresourceData mip{ zeros.data(), TerrainVT::kTableSize * 4, TerrainVT::kTableSize * TerrainVT::kTableSize * 4 };
		const std::vector<GraphResources::SubresourceData> subresources(TerrainVT::kMips, mip);
		next->pageTable->Upload(subresources);
	}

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
		next->scratch[slice] = MakeTexture(desc, std::array{ "ExtendedMaterials::TerrainVT::Scratch0", "ExtendedMaterials::TerrainVT::Scratch1",
			"ExtendedMaterials::TerrainVT::Scratch2", "ExtendedMaterials::TerrainVT::Scratch3" }[slice], Lifetime::Transient);

	desc = base;
	desc.Width = kBlocks * kMaxBakes;
	desc.Height = kBlocks;
	desc.ArraySize = kPoolSlices;
	desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	next->blocks = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Blocks", Lifetime::Transient);
	desc.ArraySize = 2;
	desc.Format = DXGI_FORMAT_R32G32_UINT;
	next->smallBlocks = MakeTexture(desc, "ExtendedMaterials::TerrainVT::SmallBlocks", Lifetime::Transient);

	desc = base;
	desc.Width = desc.Height = kTile;
	desc.ArraySize = kMaxBakes;
	desc.Format = kLandFormat;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	next->land = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Land", Lifetime::Persistent);

	static_assert(sizeof(LodTerrain::WindowCB) % 16 == 0);
	next->lodConstants = MakeBuffer(sizeof(LodTerrain::WindowCB) / 16, 16, D3D11_BIND_SHADER_RESOURCE, "ExtendedMaterials::LodTerrain::Constants", Lifetime::Persistent);
	next->requests = MakeBuffer(TerrainVT::kRequestUints, 4, D3D11_BIND_UNORDERED_ACCESS, "ExtendedMaterials::TerrainVT::Requests", Lifetime::Transient);

	const auto bytes = NoteGraphBytes(*next);

	RasterProgram::Desc lodBake{ .pixelSource = kBakeShader,
		.pixelEntry = L"TerrainVTLodBakePS",
		.vertexSource = kBakeShader,
		.vertexEntry = L"FullscreenVS",
		.languageVersion = L"2018",
		.constantWords = ShaderBindings::Words<LodBakeBlock>() };
	for (std::uint32_t slice = 0; slice < kSlices; ++slice)
		lodBake.targets.push_back({ .format = rhi::Format::R8G8B8A8_UNorm });
	// As loaded land samples its layers, so LOD land does not show their tiling.
	if (globals::features::terrainVariation.loaded)
		lodBake.defines = { { L"TERRAIN_VARIATION", L"" } };
	next->lodBake = RenderGraph::Programs::Queue("ExtendedMaterials", std::move(lodBake));
	next->compress = RenderGraph::Programs::Queue("ExtendedMaterials", ComputeProgram::Desc{ .source = kCompressShader, .constantWords = ShaderBindings::Words<CompressBlock>() });
	next->feedback = RenderGraph::Programs::Queue("ExtendedMaterials", ComputeProgram::Desc{ .source = kFeedbackShader, .constantWords = ShaderBindings::Words<FeedbackBlock>() });
	next->clearRequests = RenderGraph::Programs::Queue("ExtendedMaterials",
		ComputeProgram::Desc{ .source = kFeedbackShader, .entry = L"ClearRequests", .constantWords = ShaderBindings::Words<FeedbackBlock>() });

	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	next->bakeSampler = ShaderBindings::CreateSamplerFromD3D11(sampler);

	next->bakeLatch = RenderGraph::MakeLatch("ExtendedMaterials::TerrainVT::BakeLatch", kTilesOffset + static_cast<std::uint32_t>(sizeof(CompressTiles)));
	next->bakeGate = RenderGraph::RunGate::Create("ExtendedMaterials::TerrainVT::BakeGate", kBakeEntries);
	next->feedbackLatch = RenderGraph::MakeLatch("ExtendedMaterials::TerrainVT::FeedbackLatch", static_cast<std::uint32_t>(sizeof(org::RunReadback::Stamp)));
	next->feedbackGate = RenderGraph::RunGate::Create("ExtendedMaterials::TerrainVT::FeedbackGate", 2);
	next->groundSlots = std::make_shared<const RenderGraph::RunSlots<UploadFrame>>();
	next->tableSlots = std::make_shared<const RenderGraph::RunSlots<UploadFrame>>();
	next->poolSlots = std::make_shared<const RenderGraph::RunSlots<PoolFrame>>();
	next->readback = org::RunReadback::Create("ExtendedMaterials::TerrainVT::Feedback", { TerrainVT::kRequestUints * 4u }, RenderGraph::FatalHandler(kName));
	if (!next->readback)
		Fatal("the feedback readback could not be made");

	// Drawcall Limit Fix's land reads them by id, after the bake wrote them.
	PublishedResources::Publish(kPageTableId, *next->pageTable);
	// The pool's readers follow its versions.
	PublishedResources::Publish(kPoolId, *next->pool);
	PublishedResources::Publish(kAlbedoId, *next->poolAlbedo);
	PublishedResources::Publish(kHeightId, *next->poolHeight);
	PublishedResources::Publish(kLodDataId, *next->lodData);
	PublishedResources::Publish(kLodConstantsId, *next->lodConstants);

	using namespace RenderGraph::Frame;
	const std::weak_ptr<Impl> weak = next;
	// The clients never change, so their keys are constant.
	next->groundClient = DeclareClient<bool>(
		kGroundClientId, {}, [](const Inputs&) -> std::optional<bool> { return true; },
		[weak](const bool&, FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			return state && MakeGroundClient(*state, a_client);
		});
	next->bakeClient = DeclareClient<bool>(
		kBakeClientId, {}, [](const Inputs&) -> std::optional<bool> { return true; },
		[weak](const bool&, FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			return state && MakeBakeClient(*state, a_client);
		});
	next->feedbackClient = DeclareClient<bool>(
		kFeedbackClientId, {}, [](const Inputs&) -> std::optional<bool> { return true; },
		[weak](const bool&, FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			return state && MakeFeedbackClient(*state, a_client);
		});
	impl = next;
	logger::info("[ORG] {}: pages bake on the render graph ({} at Prepass, {} at DeferredPasses), up to {} a frame, into {} tiles{}, {:.0f} MB in all", kName, kBakeClientId,
		kFeedbackClientId, kMaxBakes, TerrainVT::kTilesX * TileRows(), impl->pool->Desc().ArraySize == kPoolSlices ? " with RMAOS" : "", static_cast<double>(bytes) / 1048576.0);
}

std::uint32_t ORGTerrainVT::TileRows() const
{
	return impl ? impl->pool->Desc().Height / kTile : 0;
}

void ORGTerrainVT::PoolChanged()
{
	if (impl)
		(void)NoteGraphBytes(*impl);
}

std::uint32_t* ORGTerrainVT::Upload::TableEntry(std::uint32_t a_mip, std::uint32_t a_x, std::uint32_t a_y) const
{
	for (const auto& copy : copies)
		if (copy.target == Target::PageTable && copy.slice == a_mip)
			return reinterpret_cast<std::uint32_t*>(staging->mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * a_y) + a_x;
	return nullptr;
}

void ORGTerrainVT::Writes::WriteTexture(Target a_target, std::uint32_t a_mip, std::uint32_t a_slice, const D3D11_BOX* a_box, const void* a_bytes, std::uint32_t a_rowPitch)
{
	struct Shape
	{
		std::uint32_t width, height, slices, block, blockBytes;
	};
	const Shape shape = a_target == Target::PageTable ? Shape{ TerrainVT::kTableSize, TerrainVT::kTableSize, TerrainVT::kMips, 1, 4 } :
	                    a_target == Target::LodData   ? Shape{ LodTerrain::kCells * LodTerrain::kSlotTexels, LodTerrain::kCells * LodTerrain::kSlotTexels + LodTerrain::kCells * 2, 1, 1, 16 } :
	                                                    Shape{ LodTerrain::kPaletteResolution, LodTerrain::kPaletteResolution, LodTerrain::kPaletteSize * LodTerrain::kPaletteLayers, 4, 16 };
	Pending write{ a_target, a_mip, a_slice, 0, 0, (std::max)(shape.width >> a_mip, 1u), (std::max)(shape.height >> a_mip, 1u), 0, 0, {} };
	if (a_slice >= shape.slices)
		RenderGraph::Fatal(kName, std::format("a write names slice {} of {}", a_slice, shape.slices));
	if (a_box) {
		if (a_box->right > write.width || a_box->bottom > write.height || a_box->left >= a_box->right || a_box->top >= a_box->bottom)
			RenderGraph::Fatal(kName, "a write's box is outside its subresource");
		write.x = a_box->left;
		write.y = a_box->top;
		write.width = a_box->right - a_box->left;
		write.height = a_box->bottom - a_box->top;
	}
	// A block-compressed mip below a block still copies a whole one.
	write.width = (write.width + shape.block - 1) / shape.block * shape.block;
	write.height = (write.height + shape.block - 1) / shape.block * shape.block;
	write.rows = write.height / shape.block;
	write.rowBytes = write.width / shape.block * shape.blockBytes;
	write.bytes.resize(static_cast<std::size_t>(write.rowBytes) * write.rows);
	const auto* source = static_cast<const std::byte*>(a_bytes);
	for (std::uint32_t y = 0; y < write.rows; ++y)
		std::memcpy(write.bytes.data() + static_cast<std::size_t>(write.rowBytes) * y, source + static_cast<std::size_t>(a_rowPitch) * y, write.rowBytes);
	pending.push_back(std::move(write));
}

void ORGTerrainVT::Writes::WriteLodConstants(std::span<const std::byte> a_bytes)
{
	if (std::ranges::equal(constants, a_bytes))
		return;
	constants.assign(a_bytes.begin(), a_bytes.end());
	constantsDirty = true;
}

void ORGTerrainVT::Writes::Reserve(std::uint64_t a_bytes, std::uint32_t a_count)
{
	for (std::uint32_t i = 0; i < a_count; ++i)
		reserved.push_back({ RenderGraph::AcquireStaging("Extended Materials terrain virtual texture", a_bytes), std::make_shared<std::atomic<bool>>(false) });
}

bool ORGTerrainVT::Writes::CanStage() const
{
	return std::ranges::any_of(reserved, [](const Reserved& a_region) { return !a_region.busy->load(std::memory_order_acquire); });
}

RenderGraph::Staging ORGTerrainVT::Writes::TakeReserved(std::uint64_t a_bytes)
{
	for (const auto& [region, busy] : reserved) {
		if (region->size < a_bytes || busy->load(std::memory_order_acquire))
			continue;
		busy->store(true, std::memory_order_relaxed);
		// Its last holder is the recording that reads it. A submission may still be queued then, so the region is free only once the
		// arena's GPU frontier has passed, as the arena's own regions are.
		return { region.get(), [busy](const org::FrameArena::Region*) {
					std::shared_ptr<const void> done(busy.get(), [busy](const void*) { busy->store(false, std::memory_order_release); });
					if (auto* runtime = org::Runtime::Current(); runtime && runtime->Arena())
						runtime->Arena()->ReleaseAfterGpu(std::move(done));
				} };
	}
	return nullptr;
}

std::shared_ptr<const ORGTerrainVT::Upload> ORGTerrainVT::Writes::Stage()
{
	if (pending.empty() && !constantsDirty)
		return nullptr;
	auto upload = std::make_shared<Upload>();
	std::uint64_t total = 0;
	for (const auto& write : pending) {
		const auto rowPitch = static_cast<std::uint32_t>(Align(write.rowBytes, kRowAlign));
		total = Align(total, kOffsetAlign);
		upload->copies.push_back({ write.target, write.mip, write.slice, write.x, write.y, write.width, write.height, rowPitch, total });
		total += static_cast<std::uint64_t>(rowPitch) * write.rows;
	}
	if (constantsDirty) {
		total = Align(total, kOffsetAlign);
		upload->constantsOffset = total;
		upload->constantsBytes = static_cast<std::uint32_t>(constants.size());
		total += constants.size();
	}
	upload->staging = TakeReserved(total);
	if (!upload->staging)
		upload->staging = RenderGraph::AcquireStaging("Extended Materials terrain virtual texture", total);
	std::byte* mapped = upload->staging->mapped;
	for (std::size_t i = 0; i < pending.size(); ++i) {
		const auto& write = pending[i];
		const auto& copy = upload->copies[i];
		for (std::uint32_t y = 0; y < write.rows; ++y)
			std::memcpy(mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * y, write.bytes.data() + static_cast<std::size_t>(write.rowBytes) * y, write.rowBytes);
	}
	if (constantsDirty)
		std::memcpy(mapped + upload->constantsOffset, constants.data(), constants.size());
	pending.clear();
	constantsDirty = false;
	return upload;
}

void ORGTerrainVT::SetSources(GroundSource a_ground, WorkSource a_work)
{
	if (IsActive()) {
		impl->ground = a_ground;
		impl->source = a_work;
	}
}

const GraphResources::Texture2D* ORGTerrainVT::LandTarget() const
{
	return impl ? impl->land.get() : nullptr;
}

void ORGTerrainVT::SetFeedback(bool a_on)
{
	if (!IsActive())
		return;
	auto& state = *impl;
	state.feedbackOn = a_on;
	if (!a_on)
		return;
	// A health line every kWindow frames with land on screen. Feedback that never comes back or marks nothing, land that never
	// bakes a page, or a texture no draw reads, is an error, which a test run's log check catches.
	constexpr std::uint32_t kWindow = 600;
	if (++state.windowFrames < kWindow)
		return;
	logger::info("[ORG] {}: {} pages baked, {} of them with loaded land, and {} feedback readbacks marking {} pages (camera on page {}, {}), read by {} commits, over {} frames with land, {} pages in all",
		kName, state.windowPages, state.windowLandPages, state.windowReadbacks, state.windowMarks, state.cameraPage[0], state.cameraPage[1], state.windowReads, kWindow, state.totalPages);
	if (!state.windowReadbacks)
		logger::error("[ORG] {}: no feedback readback arrived over {} frames with land", kName, kWindow);
	else if (!state.windowMarks)
		logger::error("[ORG] {}: no page marked over {} frames with land", kName, kWindow);
	if (!state.totalPages)
		logger::error("[ORG] {}: no page baked over {} frames with land", kName, kWindow);
	else if (!state.totalLandPages)
		logger::error("[ORG] {}: no page baked with loaded land over {} frames with land", kName, kWindow);
	if (!state.windowReads)
		logger::error("[ORG] {}: no draw sampled the pages over {} frames with land", kName, kWindow);
	state.windowFrames = state.windowPages = state.windowLandPages = state.windowReadbacks = state.windowMarks = state.windowReads = 0;
}

void ORGTerrainVT::NoteRead()
{
	if (IsActive())
		++impl->windowReads;
}

void ORGTerrainVT::DropFeedback()
{
	if (!IsActive())
		return;
	// Runs committed so far marked the previous world's pages.
	impl->firstStamp = impl->lastStamp + 1;
	impl->feedbackStamps.clear();
}

std::vector<std::uint32_t> ORGTerrainVT::TakeFeedback()
{
	if (!IsActive())
		return {};
	std::uint32_t stamp = 0;
	const auto bytes = impl->readback->Take(0, &stamp);
	if (bytes.size() < TerrainVT::kRequestUints * sizeof(std::uint32_t))
		return {};
	auto& stamps = impl->feedbackStamps;
	const bool ran = stamps.contains(stamp) && stamp >= impl->firstStamp;
	// Older runs' readbacks never arrive once a newer one has.
	stamps.erase(stamps.begin(), stamps.upper_bound(stamp));
	if (!ran)
		return {};
	++impl->windowReadbacks;
	std::vector<std::uint32_t> words(TerrainVT::kRequestUints);
	std::memcpy(words.data(), bytes.data(), words.size() * sizeof(std::uint32_t));
	for (std::uint32_t i = TerrainVT::kHeaderUints; i < TerrainVT::kOriginsOffset; ++i)
		impl->windowMarks += static_cast<std::uint32_t>(std::popcount(words[i]));
	impl->cameraPage = { static_cast<std::int32_t>(words[0]), static_cast<std::int32_t>(words[1]) };
	return words;
}

ORGTerrainVT::ORGTerrainVT() = default;
ORGTerrainVT::~ORGTerrainVT() = default;
