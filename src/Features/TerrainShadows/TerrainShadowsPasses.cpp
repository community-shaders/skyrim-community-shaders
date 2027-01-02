
#include "Features/TerrainShadows/TerrainShadowsPasses.h"

#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <DirectXTex.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/VersionedTexture.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.terrain-shadows";
	constexpr const char* kShader = "TerrainShadows/ShadowUpdate.cs.hlsl";
	// ShadowUpdate.cs.hlsl's NTHREADS, the pixels of one stripe along the light.
	constexpr std::uint32_t kStripeLength = 128;
	// Other heightmap formats are converted to R16_UNORM on the CPU.
	constexpr DXGI_FORMAT kHeightFormat = DXGI_FORMAT_R16_UNORM;
	constexpr DXGI_FORMAT kHeightBlockFormat = DXGI_FORMAT_BC4_UNORM;

	using Constants = TerrainShadows::ShadowUpdateCB;
	static_assert(sizeof(Constants) == 48, "ShadowUpdateConstants in ShadowUpdate.cs.hlsl is 48 bytes");

	// In SHADOW_UPDATE_RESOURCES order.
	struct ShadowUpdateBlock
	{
		ShaderBindings::Handle heightMap;
		ShaderBindings::Handle shadowHeights;
		ShaderBindings::Latch constants;
	};

	/** @brief Immutable. Each heightmap's client gets its own. */
	struct UpdateSpec
	{
		std::shared_ptr<const ComputeProgram> program;
		std::shared_ptr<const org::LatchBlock> latch;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		std::shared_ptr<org::Resource> heightMap;
		std::shared_ptr<org::VersionedTexture> shadowHeights;
		std::uint32_t maxDispatches = 0;
	};
}

struct TerrainShadowsPasses::Heightmap
{
	std::uint32_t width = 0, height = 0;
	int format = 0;
	std::uint32_t maxDispatches = 0;
	std::unique_ptr<GraphResources::Texture2D> texture;
	// Its first full refresh, in Impl::refresh. The shadow height map holds other contents until then.
	std::uint64_t firstRefresh = 0;

	// Held until the commit latches them.
	std::vector<Constants> pending;
	std::uint32_t pendingGroups = 0;
	bool pendingRefresh = false;
};

struct TerrainShadowsPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	// 1x1 until the first heightmap.
	RenderGraph::Frame::DeclaredTexture2D shadowHeights;
	RenderGraph::Frame::DeclaredClient client;
	// The heightmap set last. A revision's client and shadow height map are its own.
	RenderGraph::Frame::Observed<std::shared_ptr<Heightmap>> heightmap{ "TerrainShadows.HeightMap" };
	RenderGraph::Frame::OneShot refresh{ "the terrain shadows' full refresh" };

	/** @brief Submit fills its stripes. Null before the first. */
	Heightmap* Newest() const
	{
		const auto* newest = heightmap.Latest();
		return newest ? newest->get() : nullptr;
	}
};

namespace
{
	using Impl = TerrainShadowsPasses::Impl;
	using Heightmap = TerrainShadowsPasses::Heightmap;

	struct UpdateBindings
	{
		org::DeclaredViewToken heightMap, shadowHeights;
	};

	struct UpdateFrame
	{
		std::shared_ptr<const UpdateSpec> spec;
	};

	/**
	* @brief A refresh's stripes 1 and up, one gated dispatch each. Records at execution and skips unless stripe 1 is open, so steady
	* frames, which update stripe 0 only, skip its barriers.
	*/
	class RefreshPass final : public org::TypedRenderGraphPass<RefreshPass, UpdateFrame, UpdateBindings>
	{
	public:
		explicit RefreshPass(std::shared_ptr<const UpdateSpec> a_spec) :
			spec(std::move(a_spec)) {}

		UpdateBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.ShaderResource(spec->heightMap).View(),
				a_builder.UnorderedAccess(org::ResourceResolverAndRange(*spec->shadowHeights)).View() };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { FrameAnchors::RevisionOf(a_out, spec.get()); }

		UpdateFrame Prepare(const UpdateBindings&, const org::PassPrepareContext&) const { return { spec }; }

		// A kept late batch keeps its list while SkipsAtExecution's answer holds.
		static constexpr bool kRecordKeyedBySkip = true;
		// Record reads only its run, bindings and frame data, so a late recording worker may call it.
		static constexpr bool kRecordOnWorker = true;

		static bool SkipsAtExecution(const UpdateBindings&, const UpdateFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.spec->gate->IsOpen(a_recording.Run(), 1);
		}

		static void Record(const UpdateBindings& a_bindings, const UpdateFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto& spec = *a_frame.spec;
			const org::RunRef run = a_recording.Run();
			for (std::uint32_t i = 1; i < spec.maxDispatches; ++i) {
				// Each stripe reads the one before it.
				if (i > 1)
					a_recording.UavBarrier();
				const ShadowUpdateBlock block{ a_recording.Index(a_bindings.heightMap), a_recording.Index(a_bindings.shadowHeights),
					ShaderBindings::LatchOf(*spec.latch, run, i * static_cast<std::uint32_t>(sizeof(Constants))) };
				spec.gate->Dispatch(a_recording, *spec.program, ShaderBindings::Data(block), i);
			}
		}

	private:
		std::shared_ptr<const UpdateSpec> spec;
	};

	/** @brief BC4_UNORM and R16_UNORM pass through, others convert to R16_UNORM in a_converted. Null, logged, when DirectXTex cannot convert. */
	const DirectX::Image* ToHeightFormat(const DirectX::Image& a_image, DirectX::ScratchImage& a_converted)
	{
		if (a_image.format == kHeightFormat || a_image.format == kHeightBlockFormat)
			return &a_image;
		const HRESULT hr = DirectX::IsCompressed(a_image.format) ?
		                       DirectX::Decompress(a_image, kHeightFormat, a_converted) :
		                       DirectX::Convert(a_image, kHeightFormat, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, a_converted);
		if (SUCCEEDED(hr))
			return a_converted.GetImage(0, 0, 0);
		logger::error("[ORG] Terrain Shadows: the heightmap's format {} cannot be converted to R16_UNORM ({:#x})", static_cast<int>(a_image.format),
			static_cast<std::uint32_t>(hr));
		return nullptr;
	}

	/** @brief Runs only in a graph holding this heightmap's client. Its contents were uploaded when it was staged. */
	void Commit(Impl& a_impl, Heightmap& a_heightmap, org::LatchBlock& a_latch, RenderGraph::RunGate& a_gate)
	{
		if (a_heightmap.pending.empty())
			return;
		a_latch.Write(RenderGraph::RunGate::Current(), 0, std::as_bytes(std::span(a_heightmap.pending)));
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(a_heightmap.pending.size()); ++i)
			a_gate.OpenDispatch(i, a_heightmap.pendingGroups);
		if (a_heightmap.pendingRefresh)
			a_impl.refresh.Take();
	}

	void MakeUpdateClient(Impl& a_impl, const std::shared_ptr<Heightmap>& a_heightmap, FrameAnchors::ClientDesc& a_client)
	{
		using Bind = RenderGraph::AnchorPasses::Bind;
		const auto& heightmap = a_heightmap;
		const std::uint32_t maxDispatches = heightmap->maxDispatches;
		const auto latch = RenderGraph::MakeLatch("TerrainShadows::UpdateLatch", maxDispatches * static_cast<std::uint32_t>(sizeof(Constants)));
		auto gate = RenderGraph::RunGate::Create("TerrainShadows::UpdateGate", maxDispatches);
		const auto spec = std::make_shared<const UpdateSpec>(
			UpdateSpec{ a_impl.program.Get(), latch, gate, heightmap->texture->Graph(), a_impl.shadowHeights->Versioned(), maxDispatches });

		RenderGraph::AnchorPasses::Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClientId, 100, latch, gate);
		builder.Add(RenderGraph::AnchorPasses::Dispatch{ .name = "update",
			.program = spec->program,
			.bindings = { Bind::Srv(*heightmap->texture), Bind::Uav(*a_impl.shadowHeights), Bind::Latch(0) },
			.gate = 0u });
		// Records nothing in a run that is not a refresh.
		if (maxDispatches > 1)
			builder.Add(
				"refresh", FrameAnchors::PassKind::Compute,
				[spec]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<RefreshPass>(spec); }, true);
		a_client.id = kClientId;
		a_client.passes = builder.TakeOrFatal(TerrainShadowsPasses::kName);
		a_client.registerResources = [heightmap, shadowHeights = a_impl.shadowHeights](org::RenderGraph& a_graph) {
			heightmap->texture->Register(a_graph);
			shadowHeights->Register(a_graph);
		};
		a_client.commit = [impl = &a_impl, heightmap, latch, gate](const FrameAnchors::Point&) { Commit(*impl, *heightmap, *latch, *gate); };
		a_client.active = [heightmap] { return !heightmap->pending.empty(); };
		a_client.executed = [heightmap, sealed = std::make_shared<bool>(false)](const FrameAnchors::Point&) {
			heightmap->pending.clear();
			// The upload, its only write, is in by this run's submission. ORG may move the heightmap from here on (ReadOnly).
			if (!std::exchange(*sealed, true))
				::RenderGraph::Relocation::Seal(heightmap->texture->Graph());
		};
		logger::info("[ORG] Terrain Shadows: {}x{} heightmap (format {}) made its client, up to {} stripes a refresh", heightmap->width, heightmap->height,
			heightmap->format, maxDispatches);
	}
}

void TerrainShadowsPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	next->program = RenderGraph::Programs::Queue("TerrainShadows", ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<ShadowUpdateBlock>() });
	using namespace RenderGraph::Frame;
	next->shadowHeights = DeclareTexture2D(
		std::string(kShadowHeightId), DependsOn(next->heightmap.Var()),
		[state = next.get()](const Inputs& a_in) {
			const auto* heightmap = state->heightmap.Get(a_in);
			return D3D11_TEXTURE2D_DESC{ .Width = heightmap ? (*heightmap)->width : 1u,
				.Height = heightmap ? (*heightmap)->height : 1u,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R16G16_UNORM,
				.SampleDesc = { .Count = 1 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		},
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() });
	PublishedResources::Publish(*next->shadowHeights);
	next->client = DeclareClient<std::shared_ptr<Heightmap>>(
		kClientId, DependsOn(next->heightmap.Var()),
		[state = next.get()](const Inputs& a_in) {
			const auto* heightmap = state->heightmap.Get(a_in);
			return heightmap ? std::optional(*heightmap) : std::nullopt;
		},
		[state = next.get()](const std::shared_ptr<Heightmap>& a_heightmap, FrameAnchors::ClientDesc& a_client) {
			MakeUpdateClient(*state, a_heightmap, a_client);
			return true;
		});
	impl = next;
	logger::info("[ORG] Terrain Shadows: heightmaps go to the render graph, each in textures of its own size");
}

bool TerrainShadowsPasses::SetHeightmap(const DirectX::Image& a_image)
{
	if (!IsActive())
		return false;
	// The heightmap is a file from a mod: one that can't be used leaves its worldspace without terrain shadows.
	if (a_image.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || a_image.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		logger::error("[ORG] Terrain Shadows: a {}x{} heightmap is larger than a texture can be", a_image.width, a_image.height);
		return false;
	}
	DirectX::ScratchImage converted;
	const DirectX::Image* image = ToHeightFormat(a_image, converted);
	if (!image)
		return false;
	auto next = std::make_shared<Heightmap>();
	next->width = static_cast<std::uint32_t>(image->width);
	next->height = static_cast<std::uint32_t>(image->height);
	next->format = static_cast<int>(image->format);
	next->maxDispatches = ((std::max)(next->width, next->height) + kStripeLength - 1) / kStripeLength;
	const D3D11_TEXTURE2D_DESC desc{ .Width = next->width,
		.Height = next->height,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = image->format,
		.SampleDesc = { .Count = 1 },
		.Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_SHADER_RESOURCE };
	next->texture = std::make_unique<GraphResources::Texture2D>(desc, "TerrainShadows::HeightMap",
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	const GraphResources::SubresourceData bytes{ image->pixels, static_cast<UINT>(image->rowPitch), static_cast<UINT>(image->slicePitch) };
	next->texture->Upload(std::span<const GraphResources::SubresourceData>(&bytes, 1));
	next->pending.reserve(next->maxDispatches);
	next->firstRefresh = impl->refresh.Request();
	// Stripes that still wait for the last heightmap's client would take this one's request.
	if (auto* last = impl->Newest())
		last->pending.clear();
	// No stripes run until the revision that carries this value.
	impl->heightmap.Observe(next);
	logger::info("[ORG] Terrain Shadows: {}x{} heightmap (format {}) staged; it switches in with the frame revision that carries it", next->width,
		next->height, next->format);
	return true;
}

void TerrainShadowsPasses::Submit(std::span<const TerrainShadows::ShadowUpdateCB> a_dispatches, std::uint32_t a_groups, bool a_refresh)
{
	auto& heightmap = *impl->Newest();
	const auto count = (std::min)(static_cast<std::uint32_t>(a_dispatches.size()), heightmap.maxDispatches);
	heightmap.pending.assign(a_dispatches.begin(), a_dispatches.begin() + count);
	heightmap.pendingGroups = a_groups;
	heightmap.pendingRefresh = a_refresh;
}

void TerrainShadowsPasses::RequestRefresh()
{
	impl->refresh.Request();
}

bool TerrainShadowsPasses::StripesWait() const
{
	return HasHeightmap() && !impl->Newest()->pending.empty();
}

bool TerrainShadowsPasses::RefreshDue() const
{
	return impl->refresh.Due();
}

bool TerrainShadowsPasses::HoldsShadows() const
{
	return HasHeightmap() && impl->refresh.Completed() >= impl->Newest()->firstRefresh;
}

bool TerrainShadowsPasses::HasHeightmap() const
{
	return IsActive() && impl->Newest();
}

TerrainShadowsPasses::TerrainShadowsPasses() = default;
TerrainShadowsPasses::~TerrainShadowsPasses() = default;
