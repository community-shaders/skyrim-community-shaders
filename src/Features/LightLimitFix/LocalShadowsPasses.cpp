#include "LocalShadowsPasses.h"

#include "Features/LightLimitFix.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/RunSlots.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/VersionedTexture.h>
#include <rhi_feature_info.h>

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.llf.local-shadows";
	// LocalShadowCopyCS's GROUP_SIZE.
	constexpr std::uint32_t kGroupSize = 8;
	constexpr std::uint32_t kSlots = LightLimitFix::MAX_LOCAL_SHADOW_SLOTS;
	constexpr std::uint32_t kDataStride = sizeof(LightLimitFix::LocalShadowData);

	// LocalShadowCopyCS's. The gate entry of the same index says whether the copy runs.
	struct CopyConstants
	{
		std::uint32_t sourceSlice;
		std::uint32_t targetSlice;
		std::uint32_t scale;
		std::uint32_t targetSize;
	};
	static_assert(sizeof(CopyConstants) == 16);

	constexpr std::uint32_t kDataOffset = LocalShadowsPasses::kMaxCopies * sizeof(CopyConstants);

	// LOCAL_SHADOW_COPY_RESOURCES
	struct CopyBlock
	{
		ShaderBindings::Handle source, cache;
		ShaderBindings::Latch copy;
	};

	struct RunCopies
	{
		std::array<CopyConstants, LocalShadowsPasses::kMaxCopies> copies{};
		std::uint32_t count = 0;
	};

	/** @brief Made once at Setup and kept for the session. */
	struct LocalShadowShared
	{
		RenderGraph::Programs::Fixed<ComputeProgram> program;
		// Its slot count and resolution follow the settings by versions.
		RenderGraph::Frame::DeclaredTexture2D cache;
		// For WholeSliceCopyPass.
		std::shared_ptr<const org::RunSlots<RunCopies>> runCopies = std::make_shared<const org::RunSlots<RunCopies>>();
		// Every slot the setting allows, so a new slot count changes nothing here.
		std::unique_ptr<GraphResources::StructuredBuffer> data;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		// fresh: SetFrame ran since the last commit.
		RunCopies staged;
		std::uint32_t groups = 0;
		std::array<std::byte, std::size_t{ kSlots } * kDataStride> slotData{};
		bool fresh = false;
		// A frame's copies were asked for and are not submitted yet.
		bool copying = false;
	};

	/** @brief What the client's registration depends on. Within one kind of pass a new resolution or slot count is a version. */
	struct LocalShadowClientKey
	{
		bool wholeSlices = false;  // WholeSliceCopyPass, else the shader

		friend bool operator==(const LocalShadowClientKey&, const LocalShadowClientKey&) = default;
	};

	const LightLimitFix::Settings& LocalShadowSettings()
	{
		return globals::features::lightLimitFix.settings;
	}

	template <class Values>
	bool LocalShadowCacheOn(const Values& a_values)
	{
		const auto engine = a_values.Get(RenderGraph::Frame::Vars::EngineShadowMap());
		return a_values.Get(LocalShadowSettings().EnableLocalShadows) && engine.size.width != 0 && engine.slices > 1;
	}

	template <class Values>
	std::uint32_t LocalShadowCacheResolution(const Values& a_values)
	{
		const auto engine = a_values.Get(RenderGraph::Frame::Vars::EngineShadowMap());
		return LightLimitFix::LocalShadowResolutionFor(a_values.Get(LocalShadowSettings().LocalShadowResolution), engine.size.width);
	}

	/**
	* @brief The format that holds the engine map's depths exactly: a 16-bit map's values encode unchanged as R16_UNORM, and
	* the copy only takes their minimum. Anything else keeps 32-bit floats.
	*/
	DXGI_FORMAT LocalShadowCacheFormat(DXGI_FORMAT a_engine)
	{
		const bool sixteenBits = a_engine == DXGI_FORMAT_R16_TYPELESS || a_engine == DXGI_FORMAT_D16_UNORM || a_engine == DXGI_FORMAT_R16_UNORM;
		return sixteenBits ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R32_FLOAT;
	}

	/** @brief Whether the device can copy a slice of the engine map into the cache as it is, without a shader. */
	bool CanCopyWholeSlices(DXGI_FORMAT a_engine, DXGI_FORMAT a_cache)
	{
		const bool sameTexels = a_cache == DXGI_FORMAT_R16_UNORM || a_engine == DXGI_FORMAT_R32_TYPELESS || a_engine == DXGI_FORMAT_D32_FLOAT;
		::FixedFunctionFeatureInfo features{};
		const auto device = org::host::Device(*RenderGraphRuntime::Get().Host());
		return sameTexels && rhi::IsOk(device.QueryFeatureInfo(&features.header)) && features.depthColorCopies;
	}

	/** @brief Declares the cache once. One texel per slot while it is off. */
	RenderGraph::Frame::DeclaredTexture2D DeclareLocalShadowCache()
	{
		using namespace RenderGraph::Frame;
		const auto& settings = LocalShadowSettings();
		// Neither the shadow maps' format nor a declared texture's changes in a session.
		const auto engine = Inputs(nullptr).Get(Vars::EngineShadowMap());
		if (!engine.format)
			RenderGraph::Fatal(LocalShadowsPasses::kName, "the engine's shadow maps have no format yet");
		return DeclareTexture2D(
			fmt::format("{} (cache)", LocalShadowsPasses::kCacheId),
			DependsOn(settings.LocalShadowResolution, settings.LocalShadowSlots, Vars::EngineShadowMap()),
			[format = LocalShadowCacheFormat(static_cast<DXGI_FORMAT>(engine.format))](const Inputs& a_in) {
				const auto resolution = LocalShadowCacheResolution(a_in);
				const auto slots = std::clamp(a_in.Get(LocalShadowSettings().LocalShadowSlots), LightLimitFix::MIN_LOCAL_SHADOW_SLOTS, kSlots);
				return CD3D11_TEXTURE2D_DESC(format, resolution, resolution, slots, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .birth = Birth::Zero() },
			ExistsWhen(DependsOn(settings.EnableLocalShadows, Vars::EngineShadowMap()), [](const Inputs& a_in) { return LocalShadowCacheOn(a_in); }));
	}

	struct WholeSliceBindings
	{
		org::ResourceBindingToken source, cache;
	};

	struct WholeSliceFrame
	{
		std::shared_ptr<const org::RunSlots<RunCopies>> copies;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		bool operator==(const WholeSliceFrame&) const = default;
	};

	/**
	* @brief Hardware copies, for a cache with the engine map's resolution. A copy command names its slices, so the pass is recorded
	* at execution. Its list is kept while the slices stay the same.
	*/
	class WholeSliceCopyPass final : public org::TypedRenderGraphPass<WholeSliceCopyPass, WholeSliceFrame, WholeSliceBindings>
	{
	public:
		WholeSliceCopyPass(const LocalShadowShared& a_shared, FrameAnchors::Texture a_source) :
			copies(a_shared.runCopies), gate(a_shared.gate), source(std::move(a_source)), cache(a_shared.cache->Versioned()) {}

		WholeSliceBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopySource(source), a_builder.CopyDestination(org::ResourceResolverAndRange(*cache)) };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { FrameAnchors::RevisionOf(a_out, copies.get(), gate.get(), cache.get()); }

		WholeSliceFrame Prepare(const WholeSliceBindings&, const org::PassPrepareContext&) const { return { copies, gate }; }

		static constexpr bool kRecordKeyedBySkip = true;
		static constexpr bool kRecordOnWorker = true;

		// A run without copies must not repeat an earlier submission's.
		static bool SkipsAtExecution(const WholeSliceBindings&, const WholeSliceFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.gate->IsOpen(a_recording.Run(), 0);
		}

		static std::uint64_t RecordKeyAtExecution(const WholeSliceBindings&, const WholeSliceFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto run = a_frame.copies->Find(a_recording.Run());
			std::uint64_t key = 0;
			for (std::uint32_t copy = 0; run && copy < run->count; ++copy) {
				const auto& slices = run->copies[copy];
				key = (key ^ (1u << 16 | slices.sourceSlice << 8 | slices.targetSlice)) * 0x100000001B3ull;
			}
			return key;
		}

		static void Record(const WholeSliceBindings& a_bindings, const WholeSliceFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto run = a_frame.copies->Find(a_recording.Run());
			if (!run)
				return;
			const auto sourceHandle = a_recording.Resolve(a_bindings.source).GetHandle();
			const auto cacheHandle = a_recording.Resolve(a_bindings.cache).GetHandle();
			// No extent: D3D12 copies a depth subresource only whole.
			for (std::uint32_t copy = 0; copy < run->count; ++copy)
				a_recording.Commands().CopyTextureRegion({ .texture = cacheHandle, .arraySlice = run->copies[copy].targetSlice },
					{ .texture = sourceHandle, .arraySlice = run->copies[copy].sourceSlice });
		}

	private:
		std::shared_ptr<const org::RunSlots<RunCopies>> copies;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		FrameAnchors::Texture source;  // the engine's shadow maps slot
		std::shared_ptr<org::VersionedTexture> cache;
	};

	void MakeLocalShadowClient(const LocalShadowClientKey& a_key, const std::shared_ptr<LocalShadowShared>& a_shared, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		a_client.id = kClientId;
		const auto shadowMaps = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS));
		Builder builder(FrameAnchors::Anchor::EarlyPrepass, "cs.llf", 100, a_shared->latch, a_shared->gate);
		if (!shadowMaps)
			builder.Fail("the engine's shadow maps have no slot");
		// The whole capacity moves every run, so the pass does not follow the slot count.
		builder.Add("local-shadow-data", FrameAnchors::PassKind::Copy, [a_shared] {
			return MakeLatchCopy({ { a_shared->data->Graph(), kDataOffset, kSlots * kDataStride } }, a_shared->latch);
		});
		if (a_key.wholeSlices)
			builder.Add("local-shadow-copy", FrameAnchors::PassKind::Copy, [a_shared, shadowMaps] { return std::make_shared<WholeSliceCopyPass>(*a_shared, shadowMaps); }, true);
		else
			builder.Add(Dispatch{ .name = "local-shadow-copy",
				.program = a_shared->program.Get(),
				.bindings = { Bind::SrvArray(shadowMaps), Bind::UavArray(TextureOf(*a_shared->cache)), Bind::Latch(0, sizeof(CopyConstants)) },
				.gate = 0,
				.steps = LocalShadowsPasses::kMaxCopies });
		a_client.passes = builder.TakeOrFatal(LocalShadowsPasses::kName);
		a_client.registerResources = [a_shared](org::RenderGraph& a_graph) {
			a_shared->cache->Register(a_graph);
			a_shared->data->Register(a_graph);
		};
		a_client.commit = [a_shared](const FrameAnchors::Point&) {
			const org::RunRef run = RenderGraph::RunGate::Current();
			// A frame that staged nothing opens no copy, and the data stays as last staged.
			if (std::exchange(a_shared->fresh, false)) {
				// For both kinds of pass, whichever this registration has: the staged copies are the same.
				a_shared->latch->WriteValue(run, 0, a_shared->staged.copies);
				a_shared->runCopies->Store(run, std::make_shared<RunCopies>(a_shared->staged));
				for (std::uint32_t copy = 0; copy < a_shared->staged.count; ++copy)
					a_shared->gate->OpenDispatch(copy, a_shared->groups, a_shared->groups);
				FrameAnchors::AfterSubmit([a_shared] { a_shared->copying = false; });
			}
			a_shared->latch->Write(run, kDataOffset, a_shared->slotData);
		};
	}
}

struct LocalShadowsPasses::Impl
{
	std::shared_ptr<LocalShadowShared> shared;
	RenderGraph::Frame::DeclaredClient client;
	// The key of the registration that switched in.
	std::optional<LocalShadowClientKey> adopted;
	// Adopted(), once per frame.
	mutable std::uint64_t shapeFrame = UINT64_MAX;
	mutable Shape shape;
};

LocalShadowsPasses::LocalShadowsPasses() = default;
LocalShadowsPasses::~LocalShadowsPasses() = default;

void LocalShadowsPasses::Setup()
{
	if (!BeginSetup())
		return;

	auto shared = std::make_shared<LocalShadowShared>();
	shared->program = RenderGraph::Programs::Queue("LightLimitFix",
		ComputeProgram::Desc{ .source = "LightLimitFix/LocalShadowCopyCS.hlsl", .constantWords = ShaderBindings::Words<CopyBlock>() });
	CD3D11_BUFFER_DESC dataDesc(kSlots * kDataStride, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, kDataStride);
	shared->data = std::make_unique<GraphResources::StructuredBuffer>(dataDesc, kSlots, std::string(kDataId),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
	shared->latch = RenderGraph::MakeLatch("LightLimitFix::LocalShadowLatch", kDataOffset + kSlots * kDataStride);
	shared->gate = RenderGraph::RunGate::Create("LightLimitFix::LocalShadowCopyGate", kMaxCopies);
	shared->cache = DeclareLocalShadowCache();
	PublishedResources::Publish(*shared->data);
	PublishedResources::Publish(kCacheId, *shared->cache);

	using namespace RenderGraph::Frame;
	const auto& settings = LocalShadowSettings();
	auto made = std::make_unique<Impl>();
	made->shared = shared;
	const bool canCopyWhole = CanCopyWholeSlices(static_cast<DXGI_FORMAT>(Inputs(nullptr).Get(Vars::EngineShadowMap()).format), shared->cache->Desc().Format);
	made->client = DeclareClient<LocalShadowClientKey>(
		kClientId, DependsOn(settings.EnableLocalShadows, settings.LocalShadowResolution, Vars::EngineShadowMap()),
		[canCopyWhole](const Inputs& a_in) -> std::optional<LocalShadowClientKey> {
			if (!LocalShadowCacheOn(a_in))
				return std::nullopt;
			return LocalShadowClientKey{ .wholeSlices = canCopyWhole && LocalShadowCacheResolution(a_in) == a_in.Get(Vars::EngineShadowMap()).size.width };
		},
		[shared](const LocalShadowClientKey& a_key, FrameAnchors::ClientDesc& a_client) {
			MakeLocalShadowClient(a_key, shared, a_client);
			logger::info("[ORG] LLF local shadows: a client for the next revision, copying into the cache {}", a_key.wholeSlices ? "as whole slices" : "with a shader");
			return true;
		},
		[state = made.get()](const LocalShadowClientKey& a_key) {
			state->adopted = a_key;
			state->shapeFrame = UINT64_MAX;
		});
	impl = std::move(made);
	logger::info("[ORG] LLF local shadows run on the render graph at EarlyPrepass; the cache and its client follow the frame revisions");
}

LocalShadowsPasses::Shape LocalShadowsPasses::Adopted() const
{
	if (!IsActive())
		return {};
	const auto frame = RenderGraph::Frame::Driver::Current().frame;
	if (impl->shapeFrame == frame)
		return impl->shape;
	impl->shapeFrame = frame;
	impl->shape = {};
	const auto& adopted = RenderGraph::Frame::Revision::Adopted();
	if (!impl->adopted || !LocalShadowCacheOn(adopted))
		return {};
	const auto& cache = impl->shared->cache;
	const auto engine = adopted.Get(RenderGraph::Frame::Vars::EngineShadowMap());
	const auto extent = adopted.Extent(cache);
	const Shape shape{ .slots = extent[2], .resolution = extent[0], .format = cache->Desc().Format, .engineResolution = engine.size.width, .engineSlices = engine.slices, .texture = adopted.Version(cache) };
	// The copy tree-reduces the engine's texels, so the ratio must be a power of two. A cache made for newer values waits for them.
	const bool copyable = shape.resolution > 1 && shape.engineResolution % shape.resolution == 0 && std::has_single_bit(shape.engineResolution / shape.resolution);
	if (copyable && (!impl->adopted->wholeSlices || shape.resolution == shape.engineResolution))
		impl->shape = shape;
	return impl->shape;
}

void LocalShadowsPasses::SetFrame(std::span<const Copy> a_copies, std::span<const std::byte> a_data)
{
	const auto shape = Adopted();
	if (!shape)
		return;
	auto& shared = *impl->shared;
	const std::uint32_t scale = shape.engineResolution / shape.resolution;
	shared.staged = { .count = static_cast<std::uint32_t>(a_copies.size()) };
	for (std::size_t i = 0; i < a_copies.size(); ++i)
		shared.staged.copies[i] = { a_copies[i].sourceSlice, a_copies[i].targetSlot, scale, shape.resolution };
	const std::uint32_t threadsPerTexel = (std::min)(scale, kGroupSize);
	shared.groups = Util::DivideRoundUp(shape.resolution * threadsPerTexel, kGroupSize);
	// Slots past the adopted count stay zero, so no reader finds an old slot's data there.
	std::fill(std::ranges::copy(a_data, shared.slotData.begin()).out, shared.slotData.end(), std::byte{ 0 });
	shared.fresh = true;
	shared.copying = !a_copies.empty();
}

bool LocalShadowsPasses::TakeLostCopies()
{
	if (!impl || !std::exchange(impl->shared->copying, false))
		return false;
	// The engine's maps hold other lights by now.
	impl->shared->fresh = false;
	return true;
}
