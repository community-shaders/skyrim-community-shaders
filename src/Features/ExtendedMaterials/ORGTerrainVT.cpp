// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/ExtendedMaterials/ORGTerrainVT.h"

#include "Features/ExtendedMaterials/LodTerrain.h"
#include "Features/ExtendedMaterials/TerrainVT.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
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
#include "Utils/Switches.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <format>
#include <mutex>
#include <set>

namespace
{
	constexpr const char* kBakeClientId = "cs.emat.terrain-vt";
	constexpr const char* kFeedbackClientId = "cs.emat.terrain-vt.feedback";
	constexpr const char* kBakeShader = "ExtendedMaterials/TerrainVTLodBake.ps.hlsl";
	constexpr const char* kCompressShader = "ExtendedMaterials/TerrainVTCompress.cs.hlsl";
	constexpr const char* kFeedbackShader = "ExtendedMaterials/TerrainVTFeedback.cs.hlsl";
	constexpr std::int32_t kBakeOrder = 400;
	constexpr std::int32_t kFeedbackOrder = 500;

	constexpr std::uint32_t kTile = TerrainVT::kTileTexels;
	constexpr std::uint32_t kSlices = TerrainVT::kSlices;
	constexpr std::uint32_t kMaxBakes = ORGTerrainVT::kMaxBakes;
	constexpr std::uint32_t kBlocks = kTile / 4;
	static_assert(kMaxBakes == TerrainVT::kMaxBakesPerFrame);
	static_assert(kSlices == 4, "the bake draws one target per slice and the encoder reads four scratch textures");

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
		ShaderBindings::Handle blocks;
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

	/** @brief One box of one subresource, tightly packed, for the next upload. */
	struct PendingWrite
	{
		ORGTerrainVT::Target target;
		std::uint32_t mip, slice, x, y, width, height, texelBytes;
		std::vector<std::byte> bytes;
	};

	/** @brief A run's uploads: its staging region and where each write sits in it. */
	struct UploadFrame
	{
		struct Copy
		{
			ORGTerrainVT::Target target;
			std::uint32_t mip, slice, x, y, width, height, rowPitch;
			std::uint64_t offset;
		};
		RenderGraph::Staging staging;
		std::vector<Copy> copies;
		std::uint64_t constantsOffset = 0;
		std::uint32_t constantsBytes = 0;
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

	std::unique_ptr<GraphResources::Texture2D> pool, pageTable, lodData, palette, blocks, land;
	std::array<std::unique_ptr<GraphResources::Texture2D>, kSlices> scratch;
	std::unique_ptr<GraphResources::StructuredBuffer> lodConstants, requests;

	std::shared_ptr<org::LatchBlock> bakeLatch, feedbackLatch;
	std::shared_ptr<RenderGraph::RunGate> bakeGate, feedbackGate;
	std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> uploadSlots;
	std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> poolSlots;
	std::shared_ptr<org::RunReadback> readback;

	RenderGraph::Frame::DeclaredClient bakeClient, feedbackClient;

	// Render thread: written between frames, taken by the commits.
	std::vector<PendingWrite> writes;
	std::vector<std::byte> constants;
	bool constantsDirty = false;
	std::vector<Bake> bakes;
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
		.holds = "the terrain virtual texture's pool, page table and land target, and LOD terrain's data, palette and constants on the render graph" });

	std::uint32_t TexelBytes(ORGTerrainVT::Target a_target)
	{
		return a_target == ORGTerrainVT::Target::LodData ? 16u : 4u;
	}

	struct UploadBindings
	{
		org::ResourceBindingToken pageTable, lodData, palette, lodConstants;
	};

	struct UploadPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> slots;
	};

	/** @brief Copies a run's staged writes into the page table, the LOD data, the palette and the constants. An empty slot copies nothing. */
	class UploadPass final : public org::TypedRenderGraphPass<UploadPass, UploadPassFrame, UploadBindings>
	{
	public:
		explicit UploadPass(const Impl& a_impl) :
			pageTable(a_impl.pageTable->Graph()), lodData(a_impl.lodData->Graph()), palette(a_impl.palette->Graph()),
			lodConstants(a_impl.lodConstants->Graph()), slots(a_impl.uploadSlots) {}

		UploadBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopyDestination(pageTable), a_builder.CopyDestination(lodData), a_builder.CopyDestination(palette),
				a_builder.CopyDestination(lodConstants) };
		}

		// The slot is read when the run records, so the recording depends on nothing else.
		void Revision(std::vector<std::uint64_t>&) const {}

		UploadPassFrame Prepare(const UploadBindings&, const org::PassPrepareContext&) const { return { slots }; }

		// A late recording worker may record it: Record reads only its run's slot.
		static constexpr bool kRecordOnWorker = true;

		static void Record(const UploadBindings& a_bindings, const UploadPassFrame& a_pass, org::PassRecordContext& a_recording)
		{
			const auto frame = a_pass.slots->Take(a_recording.Run());
			if (!frame || !frame->staging)
				return;
			// The staging region stays until this recording's GPU work retires.
			a_recording.Retain(frame);
			auto& commands = a_recording.Commands();
			const auto buffer = frame->staging->buffer->GetAPIResource().GetHandle();
			const auto base = frame->staging->offset;
			for (const auto& copy : frame->copies) {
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
			if (frame->constantsBytes)
				commands.CopyBufferRegion(a_recording.Resolve(a_bindings.lodConstants).GetHandle(), 0, buffer, base + frame->constantsOffset, frame->constantsBytes);
		}

	private:
		std::shared_ptr<org::Resource> pageTable, lodData, palette, lodConstants;
		std::shared_ptr<const RenderGraph::RunSlots<UploadFrame>> slots;
	};

	struct PoolBindings
	{
		org::ResourceBindingToken blocks, pool;
	};

	struct PoolPassFrame
	{
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
	};

	/** @brief Copies each encoded page from the block row into its pool tile, one copy per slice. An empty slot copies nothing. */
	class PoolCopyPass final : public org::TypedRenderGraphPass<PoolCopyPass, PoolPassFrame, PoolBindings>
	{
	public:
		explicit PoolCopyPass(const Impl& a_impl) :
			blocks(a_impl.blocks->Graph()), pool(a_impl.pool->Graph()), slots(a_impl.poolSlots) {}

		PoolBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopySource(blocks), a_builder.CopyDestination(pool) };
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		PoolPassFrame Prepare(const PoolBindings&, const org::PassPrepareContext&) const { return { slots }; }

		static constexpr bool kRecordOnWorker = true;

		static void Record(const PoolBindings& a_bindings, const PoolPassFrame& a_pass, org::PassRecordContext& a_recording)
		{
			const auto frame = a_pass.slots->Take(a_recording.Run());
			if (!frame)
				return;
			auto& commands = a_recording.Commands();
			const auto source = a_recording.Resolve(a_bindings.blocks).GetHandle();
			const auto target = a_recording.Resolve(a_bindings.pool).GetHandle();
			for (const auto& bake : frame->bakes) {
				for (std::uint32_t slice = 0; slice < kSlices; ++slice) {
					// A block texel holds the 4x4 texels it encodes: the source box is in blocks, the destination in texels.
					commands.CopyTextureRegion({ .texture = target, .mip = 0, .arraySlice = slice, .x = bake.tileX * kTile, .y = bake.tileY * kTile },
						{ .texture = source, .mip = 0, .arraySlice = slice, .x = bake.scratch * kBlocks, .y = 0, .width = kBlocks, .height = kBlocks });
				}
			}
		}

	private:
		std::shared_ptr<org::Resource> blocks, pool;
		std::shared_ptr<const RenderGraph::RunSlots<PoolFrame>> slots;
	};

	/** @brief Moves the pending writes and constants into a staging region for this run's upload pass. */
	void StageUploads(Impl& a_impl, const org::RunRef& a_run)
	{
		if (a_impl.writes.empty() && !a_impl.constantsDirty) {
			a_impl.uploadSlots->Store(a_run, nullptr);
			return;
		}
		auto frame = std::make_shared<UploadFrame>();
		std::uint64_t total = 0;
		for (const auto& write : a_impl.writes) {
			const auto rowPitch = static_cast<std::uint32_t>(Align(static_cast<std::uint64_t>(write.width) * write.texelBytes, kRowAlign));
			total = Align(total, kOffsetAlign);
			frame->copies.push_back({ write.target, write.mip, write.slice, write.x, write.y, write.width, write.height, rowPitch, total });
			total += static_cast<std::uint64_t>(rowPitch) * write.height;
		}
		if (a_impl.constantsDirty) {
			total = Align(total, kOffsetAlign);
			frame->constantsOffset = total;
			frame->constantsBytes = static_cast<std::uint32_t>(a_impl.constants.size());
			total += a_impl.constants.size();
		}
		frame->staging = RenderGraph::AcquireStaging("Extended Materials terrain virtual texture", total);
		std::byte* mapped = frame->staging->mapped;
		for (std::size_t i = 0; i < a_impl.writes.size(); ++i) {
			const auto& write = a_impl.writes[i];
			const auto& copy = frame->copies[i];
			const std::size_t row = static_cast<std::size_t>(write.width) * write.texelBytes;
			for (std::uint32_t y = 0; y < write.height; ++y)
				std::memcpy(mapped + copy.offset + static_cast<std::size_t>(copy.rowPitch) * y, write.bytes.data() + row * y, row);
		}
		if (a_impl.constantsDirty)
			std::memcpy(mapped + frame->constantsOffset, a_impl.constants.data(), a_impl.constants.size());
		a_impl.writes.clear();
		a_impl.constantsDirty = false;
		a_impl.uploadSlots->Store(a_run, std::move(frame));
	}

	/** @brief This run's uploads, its pages' latch regions and gate entries, and its pool copies. */
	void CommitBakes(Impl& a_impl)
	{
		const org::RunRef run = RenderGraph::RunGate::Current();
		StageUploads(a_impl, run);
		const auto count = static_cast<std::uint32_t>((std::min)(a_impl.bakes.size(), static_cast<std::size_t>(kMaxBakes)));
		if (!count) {
			a_impl.poolSlots->Store(run, nullptr);
			return;
		}
		std::array<LodBakePage, kMaxBakes> pages{};
		CompressTiles tiles;
		std::uint32_t used = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& bake = a_impl.bakes[i];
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
		auto frame = std::make_shared<PoolFrame>();
		frame->bakes.assign(a_impl.bakes.begin(), a_impl.bakes.begin() + count);
		a_impl.poolSlots->Store(run, std::move(frame));
		a_impl.bakes.clear();
	}

	bool MakeBakeClient(Impl& a_impl, FrameAnchors::ClientDesc& a_client)
	{
		namespace AnchorPasses = RenderGraph::AnchorPasses;
		using Bind = AnchorPasses::Bind;
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kBakeClientId, kBakeOrder, a_impl.bakeLatch, a_impl.bakeGate);
		const Impl* impl = &a_impl;
		builder.Add("upload", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UploadPass>(*impl); }, true);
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
				Bind::UavArray(AnchorPasses::TextureOf(*a_impl.blocks)), Bind::SrvArray(AnchorPasses::TextureOf(*a_impl.land)), Bind::Latch(kTilesOffset) },
			.gate = kEncodeEntry });
		builder.Add("pool", FrameAnchors::PassKind::Copy, [impl]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<PoolCopyPass>(*impl); }, true);

		a_client.id = kBakeClientId;
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal(ORGTerrainVT::kName);
		a_client.gates = { a_impl.bakeGate };
		a_client.registerResources = [impl](org::RenderGraph& a_graph) {
			for (const auto* twin : { impl->pool.get(), impl->pageTable.get(), impl->lodData.get(), impl->palette.get(), impl->blocks.get(), impl->land.get() })
				twin->Register(a_graph);
			for (const auto& twin : impl->scratch)
				twin->Register(a_graph);
			impl->lodConstants->Register(a_graph);
		};
		auto* mutableImpl = &a_impl;
		a_client.commit = [mutableImpl](const FrameAnchors::Point&) { CommitBakes(*mutableImpl); };
		return true;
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
		const std::vector<Bind> bindings{ Bind::Shared(), Bind::Srv(depth), Bind::Uav(*a_impl.requests), Bind::Srv(*a_impl.pageTable) };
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

bool ORGTerrainVT::Wanted()
{
	static const bool wanted = !Switches::Off("CS_EMAT_TERRAIN_VT");
	return wanted;
}

void ORGTerrainVT::Setup()
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	using Lifetime = GraphResources::Lifetime;

	const D3D11_TEXTURE2D_DESC base{ .MipLevels = 1, .ArraySize = 1, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	auto desc = base;
	desc.Width = TerrainVT::kTilesX * kTile;
	desc.Height = TerrainVT::kTilesY * kTile;
	desc.ArraySize = kSlices;
	desc.Format = DXGI_FORMAT_BC3_UNORM;
	next->pool = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Pool", Lifetime::Persistent);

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
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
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
	desc.ArraySize = kSlices;
	desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	next->blocks = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Blocks", Lifetime::Transient);

	desc = base;
	desc.Width = desc.Height = kTile;
	desc.ArraySize = kMaxBakes;
	desc.Format = kLandFormat;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	next->land = MakeTexture(desc, "ExtendedMaterials::TerrainVT::Land", Lifetime::Persistent);

	static_assert(sizeof(LodTerrain::WindowCB) % 16 == 0);
	next->lodConstants = MakeBuffer(sizeof(LodTerrain::WindowCB) / 16, 16, D3D11_BIND_SHADER_RESOURCE, "ExtendedMaterials::LodTerrain::Constants", Lifetime::Persistent);
	next->requests = MakeBuffer(TerrainVT::kRequestUints, 4, D3D11_BIND_UNORDERED_ACCESS, "ExtendedMaterials::TerrainVT::Requests", Lifetime::Transient);

	std::uint64_t bytes = 0;
	for (const auto* twin : { next->pool.get(), next->pageTable.get(), next->lodData.get(), next->palette.get(), next->land.get() }) {
		const auto& d = twin->Desc();
		std::uint64_t perSlice = 0;
		for (UINT mip = 0; mip < d.MipLevels; ++mip) {
			const std::uint64_t w = (std::max)(d.Width >> mip, 1u), h = (std::max)(d.Height >> mip, 1u);
			perSlice += d.Format == DXGI_FORMAT_BC3_UNORM ? w * h : w * h * (d.Format == DXGI_FORMAT_R32G32B32A32_UINT ? 16 : 4);
		}
		bytes += perSlice * d.ArraySize;
	}
	g_graphBytes.store(bytes + sizeof(LodTerrain::WindowCB), std::memory_order_relaxed);

	RasterProgram::Desc lodBake{ .pixelSource = kBakeShader,
		.pixelEntry = L"TerrainVTLodBakePS",
		.vertexSource = kBakeShader,
		.vertexEntry = L"FullscreenVS",
		.languageVersion = L"2018",
		.constantWords = ShaderBindings::Words<LodBakeBlock>() };
	for (std::uint32_t slice = 0; slice < kSlices; ++slice)
		lodBake.targets.push_back({ .format = rhi::Format::R8G8B8A8_UNorm });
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
	next->uploadSlots = std::make_shared<const RenderGraph::RunSlots<UploadFrame>>();
	next->poolSlots = std::make_shared<const RenderGraph::RunSlots<PoolFrame>>();
	next->readback = org::RunReadback::Create("ExtendedMaterials::TerrainVT::Feedback", { TerrainVT::kRequestUints * 4u }, RenderGraph::FatalHandler(kName));
	if (!next->readback)
		Fatal("the feedback readback could not be made");

	// Drawcall Limit Fix's land reads them by id, after the bake wrote them.
	PublishedResources::Publish(kPageTableId, *next->pageTable);
	PublishedResources::Publish(kPoolId, *next->pool);
	PublishedResources::Publish(kLodDataId, *next->lodData);
	PublishedResources::Publish(kLodConstantsId, *next->lodConstants);

	using namespace RenderGraph::Frame;
	const std::weak_ptr<Impl> weak = next;
	// The clients never change, so their keys are constant.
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
	logger::info("[ORG] {}: pages bake on the render graph ({} at Prepass, {} at DeferredPasses), up to {} a frame", kName, kBakeClientId,
		kFeedbackClientId, kMaxBakes);
}

void ORGTerrainVT::WriteTexture(Target a_target, std::uint32_t a_mip, std::uint32_t a_slice, const D3D11_BOX* a_box, const void* a_bytes, std::uint32_t a_rowPitch)
{
	if (!IsActive() || !a_bytes)
		return;
	const auto& twin = a_target == Target::PageTable ? *impl->pageTable : a_target == Target::LodData ? *impl->lodData : *impl->palette;
	const auto& desc = twin.Desc();
	if (a_mip >= desc.MipLevels || a_slice >= desc.ArraySize)
		Fatal(std::format("a write names subresource mip {} slice {} of {}", a_mip, a_slice, desc.MipLevels * desc.ArraySize));
	const std::uint32_t mipWidth = (std::max)(desc.Width >> a_mip, 1u), mipHeight = (std::max)(desc.Height >> a_mip, 1u);
	PendingWrite write{ a_target, a_mip, a_slice, 0, 0, mipWidth, mipHeight, TexelBytes(a_target), {} };
	if (a_box) {
		if (a_box->right > mipWidth || a_box->bottom > mipHeight || a_box->left >= a_box->right || a_box->top >= a_box->bottom)
			Fatal("a write's box is outside its subresource");
		write.x = a_box->left;
		write.y = a_box->top;
		write.width = a_box->right - a_box->left;
		write.height = a_box->bottom - a_box->top;
	}
	const std::size_t row = static_cast<std::size_t>(write.width) * write.texelBytes;
	write.bytes.resize(row * write.height);
	const auto* source = static_cast<const std::byte*>(a_bytes);
	for (std::uint32_t y = 0; y < write.height; ++y)
		std::memcpy(write.bytes.data() + row * y, source + static_cast<std::size_t>(a_rowPitch) * y, row);
	impl->writes.push_back(std::move(write));
}

void ORGTerrainVT::WriteLodConstants(std::span<const std::byte> a_bytes)
{
	if (!IsActive())
		return;
	impl->constants.assign(a_bytes.begin(), a_bytes.end());
	impl->constantsDirty = true;
}

void ORGTerrainVT::SetBakes(std::span<const Bake> a_bakes)
{
	if (!IsActive())
		return;
	std::uint32_t taken = 0;
	for (const auto& bake : a_bakes) {
		if (bake.scratch >= kMaxBakes || (taken >> bake.scratch) & 1)
			Fatal(std::format("a page takes scratch tile {}, which is past the row or another page's", bake.scratch));
		taken |= 1u << bake.scratch;
	}
	impl->bakes.assign(a_bakes.begin(), a_bakes.end());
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
