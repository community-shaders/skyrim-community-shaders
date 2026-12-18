#include "ORGDeferredComposite.h"

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RenderGraphRuntime.h"

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Deferred.h"
#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/ORGDynamicCubemaps.h"
#include "Features/IBL.h"
#include "Features/IBL/ORGIBL.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceGI/ORGScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/ORGSkylighting.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/D3D.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.deferred";
	constexpr const char* kShader = "DeferredCompositeCS.hlsl";

	using ShaderBindings::Handle;

	// In DEFERRED_COMPOSITE_RESOURCES order.
	struct CompositeBlock
	{
		SharedConstants::Handles shared;
		Handle specular, albedo, normalRoughness, masks, masks2;
		Handle mainRW, normalsRW, motionVectorsRW;
		Handle depth, reflectance, env, envReflections;
		Handle linearSampler;
		Handle skylightingProbes;
		Handle ssgiAo, ssgiY, ssgiCoCg, ssgiSpecular;
		Handle envIBL, skyIBL;
		Handle skylightingCoverage, skylightingZenith;
	};
	static_assert(sizeof(CompositeBlock) == 104, "matches the shader's push block (check-dual-target-shaders reports 104 bytes)");

	// The D3D11 composite's slots for other features' outputs.
	constexpr std::array<std::uint32_t, 11> kViewSlots{ 6, 7, 8, 10, 11, 12, 13, 14, 15, 21, 22 };
	constexpr std::uint32_t kSkylightingCoverageSlot = 21;

	/** @brief In kViewSlots order. The producer's published id; Deferred binds the uncompressed cubemaps. */
	struct SlotSource
	{
		std::string_view id;
		bool cube = false;
	};
	constexpr std::array<SlotSource, kViewSlots.size()> kSlotSources{ {
		{ ORGDynamicCubemaps::kEnvId, true },
		{ ORGDynamicCubemaps::kEnvReflectionsId, true },
		{ ORGSkylighting::kProbeArrayId, false },
		{ ORGScreenSpaceGI::kAoId, false },
		{ ORGScreenSpaceGI::kYId, false },
		{ ORGScreenSpaceGI::kCoCgId, false },
		{ ORGScreenSpaceGI::kSpecularId, false },
		{ ORGIBL::kEnvId, false },
		{ ORGIBL::kSkyId, false },
		{ ORGSkylighting::kCoverageId, false },
		{ ORGSkylighting::kZenithId, false },
	} };

	/** @brief The producer's published resource, ordered after its writes. Without one, the null descriptor, as D3D11 binds nothing there. */
	struct SlotInput
	{
		std::string_view published;
		bool cube = false;

		bool operator==(const SlotInput&) const = default;
	};

	// The engine swaps the normals target with its twin every frame, so both are imported and each execution picks one.
	constexpr std::array<std::uint32_t, 2> kNormalsTargets{ RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK,
		RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_SWAP };

	/** @brief Imported once. Null reflectance and depth are not read. */
	struct Targets
	{
		FrameAnchors::Texture specular, albedo, normalRoughness, masks, masks2, reflectance, depth;
		FrameAnchors::Texture main, motionVectors;
		std::array<FrameAnchors::Texture, 2> normals;
		std::array<SlotInput, kViewSlots.size()> inputs;

		bool operator==(const Targets&) const = default;
	};

	/** @brief What SetFrame sees that is no variable yet: which main target the engine composites into, and the inputs' producers. */
	struct Seen
	{
		std::uint32_t main = 0;
		std::array<SlotInput, kViewSlots.size()> inputs;

		bool operator==(const Seen&) const = default;
	};

	/** @brief Immutable once published. Recordings that read one keep it until their GPU work retires. */
	struct Execution
	{
		std::shared_ptr<const ComputeProgram> program;
		std::uint32_t groupsX = 0, groupsY = 0;
		std::uint32_t normals = 0;  // which of kNormalsTargets the composite writes
		Handle null = 0;            // for a slot with no input
		Handle sampler = 0;
		std::shared_ptr<const void> nullOwner;  // kept through GPU completion
	};

	struct Shared
	{
		Targets targets;
		// By run. The pass may record on the submission thread after the render thread chose the next frame's.
		::RenderGraph::RunSlots<Execution> executions;
		// Gated so the pass can run in a frame phase.
		std::shared_ptr<const RenderGraph::RunGate> gate;
	};

	struct CompositeBindings
	{
		SharedConstants::Bindings shared;
		org::DeclaredViewToken specular, albedo, normalRoughness, masks, masks2, reflectance, depth;
		org::DeclaredViewToken main, motionVectors;
		std::array<org::DeclaredViewToken, 2> normals;
		std::array<org::DeclaredViewToken, kViewSlots.size()> inputs;
		std::array<bool, kViewSlots.size()> declared{};
	};

	struct CompositeFrame
	{
		std::shared_ptr<const Shared> shared;
		bool reflectance = false, depth = false;
	};

	class CompositePass final : public org::TypedRenderGraphPass<CompositePass, CompositeFrame, CompositeBindings>
	{
	public:
		explicit CompositePass(std::shared_ptr<Shared> a_shared) :
			shared(std::move(a_shared)) {}

		CompositeBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const auto& t = shared->targets;
			CompositeBindings bindings{};
			bindings.shared = SharedConstants::Declare(a_builder);
			bindings.specular = a_builder.ShaderResource(t.specular).View();
			bindings.albedo = a_builder.ShaderResource(t.albedo).View();
			bindings.normalRoughness = a_builder.ShaderResource(t.normalRoughness).View();
			bindings.masks = a_builder.ShaderResource(t.masks).View();
			bindings.masks2 = a_builder.ShaderResource(t.masks2).View();
			if (t.reflectance)
				bindings.reflectance = a_builder.ShaderResource(t.reflectance).View();
			if (t.depth)
				bindings.depth = a_builder.ShaderResource(t.depth).View();
			bindings.main = a_builder.UnorderedAccess(t.main).View();
			for (std::size_t i = 0; i < t.normals.size(); ++i)
				bindings.normals[i] = a_builder.UnorderedAccess(t.normals[i]).View();
			bindings.motionVectors = a_builder.UnorderedAccess(t.motionVectors).View();
			for (std::size_t i = 0; i < t.inputs.size(); ++i) {
				const auto& input = t.inputs[i];
				if (!input.published.empty() && PublishedResources::IsRegistered(input.published)) {
					const org::SrvView view{ .variant = input.cube ? static_cast<std::uint32_t>(org::SRVViewType::TextureCube) : UINT32_MAX };
					bindings.inputs[i] = a_builder.ShaderResource(org::ResourceIdentifier(input.published), view).View();
					bindings.declared[i] = true;
				}
			}
			return bindings;
		}

		// What changes between frames is the run's execution, which Record reads.
		void Revision(std::vector<std::uint64_t>&) const {}

		// A late recording worker may record it: Record reads its run's gate and execution, and the targets fixed at registration.
		static bool RecordOnWorker() { return ::RenderGraph::AnchorPassesRecordOnWorker(); }

		// The prepared frame outlives the frame it was made in, across changes of render size, so it holds no execution.
		CompositeFrame Prepare(const CompositeBindings&, const org::PassPrepareContext&) const
		{
			return { shared, static_cast<bool>(shared->targets.reflectance), static_cast<bool>(shared->targets.depth) };
		}

		// A run that chose no execution records only barriers.
		static bool SkipsAtExecution(const CompositeBindings&, const CompositeFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return a_frame.shared && a_frame.shared->gate && !a_frame.shared->gate->IsOpen(a_recording.Run(), 0);
		}

		static void Record(const CompositeBindings& a_bindings, const CompositeFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto executionRef = a_frame.shared ? a_frame.shared->executions.Find(a_recording.Run()) : nullptr;
			const auto* execution = executionRef.get();
			if (!execution || !execution->program)
				return;
			// The descriptors it names live as long as any submission of this recording.
			a_recording.Retain(executionRef);
			const Handle null = execution->null;
			std::array<Handle, kViewSlots.size()> inputs{};
			for (std::size_t i = 0; i < inputs.size(); ++i)
				inputs[i] = a_bindings.declared[i] ? a_recording.Index(a_bindings.inputs[i]) : null;
			CompositeBlock block{};
			block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
			block.specular = a_recording.Index(a_bindings.specular);
			block.albedo = a_recording.Index(a_bindings.albedo);
			block.normalRoughness = a_recording.Index(a_bindings.normalRoughness);
			block.masks = a_recording.Index(a_bindings.masks);
			block.masks2 = a_recording.Index(a_bindings.masks2);
			block.mainRW = a_recording.Index(a_bindings.main);
			block.normalsRW = a_recording.Index(a_bindings.normals[execution->normals]);
			block.motionVectorsRW = a_recording.Index(a_bindings.motionVectors);
			block.depth = a_frame.depth ? a_recording.Index(a_bindings.depth) : null;
			block.reflectance = a_frame.reflectance ? a_recording.Index(a_bindings.reflectance) : null;
			block.env = inputs[0];
			block.envReflections = inputs[1];
			block.linearSampler = execution->sampler;
			block.skylightingProbes = inputs[2];
			block.ssgiAo = inputs[3];
			block.ssgiY = inputs[4];
			block.ssgiCoCg = inputs[5];
			block.ssgiSpecular = inputs[6];
			block.envIBL = inputs[7];
			block.skyIBL = inputs[8];
			block.skylightingCoverage = inputs[9];
			block.skylightingZenith = inputs[10];
			execution->program->Dispatch(a_recording, ShaderBindings::Data(block), execution->groupsX, execution->groupsY, 1);
		}

	private:
		std::shared_ptr<Shared> shared;
	};

	/** @brief ComputeProgram adds the common defines, as Util::CompileShader does. */
	std::vector<std::pair<std::wstring, std::wstring>> CompositeDefines(bool a_interior, bool a_ssgiSpecular)
	{
		const auto wide = [](const char* a_text) { return a_text ? std::wstring(a_text, a_text + std::strlen(a_text)) : std::wstring(); };
		std::vector<std::pair<std::wstring, std::wstring>> defines;
		for (const auto& [name, value] : Deferred::CompositeDefines(a_interior, a_ssgiSpecular))
			defines.emplace_back(wide(name), wide(value));
		return defines;
	}
}

struct ORGDeferredComposite::Impl
{
	std::shared_ptr<Shared> shared;
	// Queued at Setup. Hot reload swaps their pipelines in place (RenderGraphRuntime::RequestShaderReload).
	// By interior, then by Screen Space GI's specular, which a setting switches without a new revision.
	std::array<std::array<RenderGraph::Programs::Fixed<ComputeProgram>, 2>, 2> programs;
	org::OwnedDescriptorBinding sampler;
	DCLF::GpuTextures::Binding null;
	// What SetFrame last saw, which the declared client's key reads. The engine targets are stable slots.
	RenderGraph::Frame::Observed<Seen> seen{ "DeferredComposite.Targets" };
	RenderGraph::Frame::DeclaredClient client;

	Frame frame{};
	std::uint32_t normals = 0;
	bool frameReady = false;
	// Why SetFrame could not give the graph this frame. Empty when it could.
	std::string_view refusal;
	// The engine alternates normals targets, so each frame reuses one of these.
	std::array<std::shared_ptr<const Execution>, 2> byNormals;
	bool composited = false;
	std::shared_ptr<RenderGraph::RunGate> gate;

	void QueuePrograms()
	{
		const auto queue = [](bool a_interior, bool a_ssgiSpecular) {
			return RenderGraph::Programs::Queue("DeferredComposite",
				ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<CompositeBlock>(), .defines = CompositeDefines(a_interior, a_ssgiSpecular) });
		};
		for (const bool interior : { false, true }) {
			programs[interior][false] = queue(interior, false);
			// Without Screen Space GI the two are the same program.
			if (globals::features::screenSpaceGI.loaded)
				programs[interior][true] = queue(interior, true);
		}
	}

	/** @brief The main target and the inputs' producers of a_frame. */
	static Seen SeenOf(const Frame& a_frame)
	{
		Seen seen{ .main = a_frame.main };
		for (std::size_t i = 0; i < kViewSlots.size(); ++i) {
			const auto slot = kViewSlots[i];
			seen.inputs[i] = InputOf(i, slot < kSkylightingCoverageSlot ? a_frame.views[slot] : a_frame.skylightingCoverage[slot - kSkylightingCoverageSlot]);
		}
		return seen;
	}

	/** @brief Nothing when one cannot be imported. The engine targets' slots are the same for the session. */
	static std::optional<Targets> TargetsFor(const Seen& a_seen)
	{
		Targets t;
		t.specular = FrameAnchors::EngineTexture(FrameAnchors::Colour(SPECULAR));
		t.albedo = FrameAnchors::EngineTexture(FrameAnchors::Colour(ALBEDO));
		t.normalRoughness = FrameAnchors::EngineTexture(FrameAnchors::Colour(NORMALROUGHNESS));
		t.masks = FrameAnchors::EngineTexture(FrameAnchors::Colour(MASKS));
		t.masks2 = FrameAnchors::EngineTexture(FrameAnchors::Colour(MASKS2));
		t.main = FrameAnchors::EngineTexture(FrameAnchors::Colour(a_seen.main));
		for (std::size_t i = 0; i < kNormalsTargets.size(); ++i)
			t.normals[i] = FrameAnchors::EngineTexture(FrameAnchors::Colour(kNormalsTargets[i]));
		t.motionVectors = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
		// As the D3D11 composite, depth and reflectance only with Dynamic Cubemaps.
		if (globals::features::dynamicCubemaps.loaded) {
			t.reflectance = FrameAnchors::EngineTexture(FrameAnchors::Colour(REFLECTANCE));
			t.depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
			if (!t.reflectance || !t.depth)
				return std::nullopt;
		}
		if (!t.specular || !t.albedo || !t.normalRoughness || !t.masks || !t.masks2 || !t.main || !t.normals[0] || !t.normals[1] || !t.motionVectors)
			return std::nullopt;
		t.inputs = a_seen.inputs;
		return t;
	}

	/**
	* @brief The producer's published id while D3D11 binds a view there and the id is published. The view only says the slot is
	* bound; which resource it is does not matter. Otherwise the null descriptor, as D3D11 binds nothing there.
	*/
	static SlotInput InputOf(std::size_t a_slot, ID3D11ShaderResourceView* a_view)
	{
		const auto& source = kSlotSources[a_slot];
		SlotInput input{ .cube = source.cube };
		if (a_view && PublishedResources::IsPublished(source.id))
			input.published = source.id;
		return input;
	}

	/** @brief The registration for a_targets, made when a revision starts. The commit of the registration the frame holds sets shared. */
	bool Make(const Targets& a_targets, FrameAnchors::ClientDesc& a_client)
	{
		if (!gate)
			gate = RenderGraph::RunGate::Create(kClientId, 1);
		auto next = std::make_shared<Shared>();
		next->targets = a_targets;
		next->gate = gate;
		a_client = FrameAnchors::ClientDesc{
			.id = kClientId,
			.passes = { { .name = "cs.deferred.composite",
				.anchor = FrameAnchors::Anchor::DeferredComposite,
				.order = 0,
				.make = [next] {
					return std::static_pointer_cast<org::RenderPass>(
						std::make_shared<CompositePass>(next));
				},
				// The commit chooses the execution, so record then.
				.atExecution = true } },
			.commit = [this, next](const FrameAnchors::Point&) {
				// The registration that commits is the one the frame's graph holds.
				if (shared != next) {
					shared = next;
					// Recordings that read the old executions keep them.
					byNormals = {};
				}
				auto execution = Commit();
				composited = execution != nullptr;
				if (auto* host = RenderGraphRuntime::Get().Host())
					shared->executions.Store(org::host::CurrentRun(*host), std::move(execution));
				if (composited)
					gate->OpenDispatch(0, 1);
			},
			.active = [this] { return frameReady; },
			.sharedConstants = true,
			.gates = { gate },
		};
		logger::info("[ORG] Deferred composite: a client for the next revision on the DeferredComposite anchor");
		return true;
	}

	/** @brief Setup. The client follows what SetFrame saw. */
	void Declare()
	{
		client = RenderGraph::Frame::DeclareClient<Targets>(
			kClientId, RenderGraph::Frame::DependsOn(seen.Var()),
			[this](const RenderGraph::Frame::Inputs& a_in) -> std::optional<Targets> {
				const auto* value = seen.Get(a_in);
				return value ? TargetsFor(*value) : std::nullopt;
			},
			[this](const Targets& a_targets, FrameAnchors::ClientDesc& a_client) { return Make(a_targets, a_client); });
	}

	/** @brief This frame's execution, a new one only when the inputs changed. Null when the frame has no composite. */
	std::shared_ptr<const Execution> Commit()
	{
		if (!frameReady || !shared)
			return nullptr;
		// Made inside the first epoch, where the descriptor service exists.
		if (!sampler) {
			// Deferred::linearSampler's description.
			rhi::SamplerDesc samplerDesc{};
			samplerDesc.minFilter = rhi::Filter::Linear;
			samplerDesc.magFilter = rhi::Filter::Linear;
			samplerDesc.mipFilter = rhi::MipFilter::Linear;
			samplerDesc.addressU = samplerDesc.addressV = samplerDesc.addressW = rhi::AddressMode::Clamp;
			samplerDesc.minLod = 0.0f;
			samplerDesc.maxLod = D3D11_FLOAT32_MAX;
			sampler = ShaderBindings::CreateSampler(samplerDesc);
			null = DCLF::GpuTextures::Get().NullBinding();
			if (!sampler)
				Fatal("its sampler could not be created");
			if (!null)
				Fatal("the null descriptor could not be made");
		}
		const auto program = programs[frame.interior][frame.ssgiSpecular].Get();
#if !defined(CS_RELEASE_PROFILE)
		// What a capture's size check must find: the smallest size the composite ever had, kept for good.
		if (static const bool pinned = Switches::On("CS_TEST_PIN_COMPOSITE_SIZE"); pinned) {
			static std::uint32_t smallestX = UINT32_MAX, smallestY = UINT32_MAX;
			frame.groupsX = smallestX = std::min(smallestX, frame.groupsX);
			frame.groupsY = smallestY = std::min(smallestY, frame.groupsY);
		}
#endif
		auto& cached = byNormals[normals];
		if (cached && cached->program == program && cached->groupsX == frame.groupsX && cached->groupsY == frame.groupsY)
			return cached;
		auto next = std::make_shared<Execution>();
		next->program = program;
		next->groupsX = frame.groupsX;
		next->groupsY = frame.groupsY;
		next->normals = normals;
		next->null = null.index;
		next->sampler = sampler.Index();
		next->nullOwner = null.owner;
		cached = std::move(next);
		return cached;
	}
};

ORGDeferredComposite::ORGDeferredComposite() = default;
ORGDeferredComposite::~ORGDeferredComposite() = default;

void ORGDeferredComposite::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	state->QueuePrograms();
	state->Declare();
	impl = std::move(state);
	logger::info("[ORG] Deferred composite runs on the render graph");
}

void ORGDeferredComposite::SetFrame(const Frame& a_frame)
{
	if (!impl)
		return;
	impl->frameReady = false;
	impl->composited = false;
	impl->refusal = {};
	// D3D11 reads a null 3D texture here, which the graph has no descriptor for.
	if (globals::features::skylighting.loaded && !a_frame.views[8]) {
		impl->refusal = "Skylighting's probe array is null";
		return;
	}
	const auto normals = std::ranges::find(kNormalsTargets, a_frame.normals);
	if (normals == kNormalsTargets.end()) {
		impl->refusal = "the normals target is not one the pass declares";
		return;
	}
	const auto seen = Impl::SeenOf(a_frame);
	if (!Impl::TargetsFor(seen)) {
		impl->refusal = "an engine target could not be imported";
		return;
	}
	// A new main target or producer registers the client again when the next revision starts. Until it switches in, the held one composites.
	if (impl->seen.Observe(seen))
		logger::info("[ORG] Deferred composite: new inputs (main target {}); the client is made again at the next revision", a_frame.main);
	if (!impl->client.Registered())
		return;
	impl->frame = a_frame;
	impl->normals = static_cast<std::uint32_t>(normals - kNormalsTargets.begin());
	impl->frameReady = true;
}

bool ORGDeferredComposite::Composited() const
{
	return impl && impl->composited;
}

bool ORGDeferredComposite::Lagged() const
{
	return impl && !impl->composited && impl->refusal.empty();
}

std::string_view ORGDeferredComposite::Refusal() const
{
	if (!impl)
		return RenderGraph::Engine::GraphMode() ? "the composite was not set up" : std::string_view{};
	return impl->composited ? std::string_view{} : impl->refusal;
}

std::optional<ORGDeferredComposite::GraphFrame> ORGDeferredComposite::GraphComposite() const
{
	if (!impl || !impl->client.Registered() || !impl->frameReady)
		return std::nullopt;
	return GraphFrame{ impl->frame.main, impl->frame.interior };
}

