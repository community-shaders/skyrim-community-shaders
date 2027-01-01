#include "DeferredComposite.h"

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include "Deferred.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/DynamicCubemapsPasses.h"
#include "Features/IBL.h"
#include "Features/IBL/IBLPasses.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceGI/ScreenSpaceGIPasses.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"
#include "Features/TerrainBlending.h"
#include "Globals.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/WorldPass.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <array>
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
		std::array<Handle, 5> gbuffer;  // kGBuffer
		Handle mainRW, normalsRW, motionVectorsRW;
		Handle depth, reflectance;
		std::array<Handle, 2> cubemaps;  // the first of kSlotSources
		Handle linearSampler;
		std::array<Handle, 9> inputs;  // the others
	};
	static_assert(sizeof(CompositeBlock) == 100, "matches the shader's push block (validate-shaders.py reports 100 bytes)");

	using Null = org::runtime::NullViewKind;

	/** @brief A producer's published id, and the dimension the shader declares. */
	struct SlotSource
	{
		std::string_view id;
		Null dimension = Null::Texture2D;
	};
	// In the block's order. The cubemaps are the uncompressed ones.
	constexpr std::array<SlotSource, 11> kSlotSources{ {
		{ DynamicCubemapsPasses::kEnvId, Null::TextureCube },
		{ DynamicCubemapsPasses::kEnvReflectionsId, Null::TextureCube },
		{ SkylightingPasses::kProbeArrayId, Null::Texture3D },
		{ ScreenSpaceGIPasses::kAoId },
		{ ScreenSpaceGIPasses::kYId },
		{ ScreenSpaceGIPasses::kCoCgId },
		{ ScreenSpaceGIPasses::kSpecularId },
		{ IBLPasses::kEnvId },
		{ IBLPasses::kSkyId },
		{ SkylightingPasses::kCoverageId, Null::Texture3D },
		{ SkylightingPasses::kZenithId },
	} };

	constexpr std::array<RE::RENDER_TARGET, 5> kGBuffer{ SPECULAR, ALBEDO, NORMALROUGHNESS, MASKS, MASKS2 };

	// The engine swaps the normals target with its twin every frame, so both are imported and each run picks one.
	constexpr std::array<std::uint32_t, 2> kNormalsTargets{ RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK,
		RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_SWAP };

	struct Targets
	{
		std::array<FrameAnchors::Texture, kGBuffer.size()> gbuffer;
		FrameAnchors::Texture reflectance, depth, main, motionVectors;
		std::array<FrameAnchors::Texture, kNormalsTargets.size()> normals;
	};

	/** @brief One run's. */
	struct Execution
	{
		std::shared_ptr<const ComputeProgram> program;
		std::uint32_t groupsX = 0, groupsY = 0;
		std::uint32_t normals = 0;  // which of kNormalsTargets the composite writes
	};

	struct Shared
	{
		Targets targets;
		org::OwnedDescriptorBinding sampler = ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp);
		// By run. The pass may record on the submission thread after the render thread chose the next frame's.
		::RenderGraph::RunSlots<Execution> executions;
		std::shared_ptr<const RenderGraph::RunGate> gate;
	};

	struct CompositeBindings
	{
		SharedConstants::Bindings shared;
		std::array<org::DeclaredViewToken, kGBuffer.size()> gbuffer;
		org::DeclaredViewToken reflectance, depth, main, motionVectors;
		std::array<org::DeclaredViewToken, 2> normals;
		std::array<org::DeclaredViewToken, kSlotSources.size()> inputs;
		std::array<bool, kSlotSources.size()> declared{};
	};

	struct CompositeFrame
	{
		std::shared_ptr<const Shared> shared;
	};

	class CompositePass final : public org::TypedRenderGraphPass<CompositePass, CompositeFrame, CompositeBindings>
	{
	public:
		explicit CompositePass(std::shared_ptr<const Shared> a_shared) :
			shared(std::move(a_shared)) {}

		CompositeBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const auto& t = shared->targets;
			CompositeBindings bindings{};
			bindings.shared = SharedConstants::Declare(a_builder);
			for (std::size_t i = 0; i < t.gbuffer.size(); ++i)
				bindings.gbuffer[i] = a_builder.ShaderResource(t.gbuffer[i]).View();
			bindings.reflectance = a_builder.ShaderResource(t.reflectance).View();
			bindings.depth = a_builder.ShaderResource(t.depth).View();
			bindings.main = a_builder.UnorderedAccess(t.main).View();
			for (std::size_t i = 0; i < t.normals.size(); ++i)
				bindings.normals[i] = a_builder.UnorderedAccess(t.normals[i]).View();
			bindings.motionVectors = a_builder.UnorderedAccess(t.motionVectors).View();
			for (std::size_t i = 0; i < kSlotSources.size(); ++i) {
				const auto& source = kSlotSources[i];
				if (PublishedResources::IsRegistered(source.id)) {
					const org::SrvView view{ .variant = source.dimension == Null::TextureCube ? static_cast<std::uint32_t>(org::SRVViewType::TextureCube) : UINT32_MAX };
					bindings.inputs[i] = a_builder.ShaderResource(org::ResourceIdentifier(source.id), view).View();
					bindings.declared[i] = true;
				}
			}
			return bindings;
		}

		// What changes between frames is the run's execution, which Record reads.
		void Revision(std::vector<std::uint64_t>&) const {}

		// Record reads only its run's gate and execution, and the targets fixed at registration.
		static constexpr bool kRecordOnWorker = true;

		// The prepared frame outlives the frame it was made in, across changes of render size, so it holds no execution.
		CompositeFrame Prepare(const CompositeBindings&, const org::PassPrepareContext&) const { return { shared }; }

		static bool SkipsAtExecution(const CompositeBindings&, const CompositeFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.shared->gate->IsOpen(a_recording.Run(), 0);
		}

		static void Record(const CompositeBindings& a_bindings, const CompositeFrame& a_frame, org::PassRecordContext& a_recording)
		{
			const auto execution = a_frame.shared->executions.Find(a_recording.Run());
			if (!execution || !execution->program)
				return;
			// Its program lives as long as any submission of this recording.
			a_recording.Retain(execution);
			const auto& shared = *a_frame.shared;
			std::array<Handle, kSlotSources.size()> inputs{};
			for (std::size_t i = 0; i < inputs.size(); ++i)
				inputs[i] = a_bindings.declared[i] ? a_recording.Index(a_bindings.inputs[i]) : DCLF::GpuTextures::Get().NullIndex(kSlotSources[i].dimension);
			CompositeBlock block{};
			block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
			for (std::size_t i = 0; i < block.gbuffer.size(); ++i)
				block.gbuffer[i] = a_recording.Index(a_bindings.gbuffer[i]);
			block.mainRW = a_recording.Index(a_bindings.main);
			block.normalsRW = a_recording.Index(a_bindings.normals[execution->normals]);
			block.motionVectorsRW = a_recording.Index(a_bindings.motionVectors);
			block.depth = a_recording.Index(a_bindings.depth);
			block.reflectance = a_recording.Index(a_bindings.reflectance);
			std::copy_n(inputs.begin(), block.cubemaps.size(), block.cubemaps.begin());
			block.linearSampler = shared.sampler.Index();
			std::copy_n(inputs.begin() + block.cubemaps.size(), block.inputs.size(), block.inputs.begin());
			execution->program->Dispatch(a_recording, ShaderBindings::Data(block), execution->groupsX, execution->groupsY, 1);
		}

	private:
		std::shared_ptr<const Shared> shared;
	};

	/** @brief INTERIOR, and the loaded features the shader reads. ComputeProgram adds the common ones. */
	std::vector<std::pair<std::wstring, std::wstring>> CompositeDefines(bool a_interior, bool a_ssgiSpecular)
	{
		std::vector<std::pair<std::wstring, std::wstring>> defines;
		const auto add = [&](bool a_on, const wchar_t* a_name) {
			if (a_on)
				defines.emplace_back(a_name, L"");
		};
		const bool ssgi = globals::features::screenSpaceGI.loaded;
		add(a_interior, L"INTERIOR");
		add(globals::features::dynamicCubemaps.loaded, L"DYNAMIC_CUBEMAPS");
		// Interiors have no sky to occlude.
		add(!a_interior && globals::features::skylighting.loaded, L"SKYLIGHTING");
		add(ssgi, L"SSGI");
		add(ssgi && a_ssgiSpecular, L"SSGI_SPECULAR");
		add(globals::features::ibl.loaded, L"IBL");
		// Flips DepthTexture's type from Texture2D<unorm float>, the game's depth, to Texture2D<float>, the blended depth.
		add(globals::features::terrainBlending.loaded, L"TERRAIN_BLENDING");
		return defines;
	}
}

struct DeferredComposite::Impl
{
	std::shared_ptr<Shared> shared = std::make_shared<Shared>();
	// By interior, then by Screen Space GI's specular, which a setting switches without a new revision.
	std::array<std::array<RenderGraph::Programs::Fixed<ComputeProgram>, 2>, 2> programs;
	std::shared_ptr<RenderGraph::RunGate> gate = RenderGraph::RunGate::Create(kClientId, 1);
	RenderGraph::Frame::DeclaredClient client;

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

	void Make(FrameAnchors::ClientDesc& a_client)
	{
		const auto take = [](FrameAnchors::TargetRef a_target) {
			auto texture = FrameAnchors::EngineTexture(a_target);
			if (!texture)
				Fatal("an engine target cannot be imported");
			return texture;
		};
		auto& targets = shared->targets;
		std::ranges::transform(kGBuffer, targets.gbuffer.begin(), [&](RE::RENDER_TARGET a_target) { return take(FrameAnchors::Colour(a_target)); });
		std::ranges::transform(kNormalsTargets, targets.normals.begin(), [&](std::uint32_t a_target) { return take(FrameAnchors::Colour(a_target)); });
		targets.main = take(FrameAnchors::Colour(RE::RENDER_TARGETS::kMAIN));
		targets.motionVectors = take(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
		targets.reflectance = take(FrameAnchors::Colour(REFLECTANCE));
		targets.depth = take(FrameAnchors::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY));
		shared->gate = gate;
		a_client.passes = { { .name = "cs.deferred.composite",
			.anchor = FrameAnchors::Anchor::DeferredComposite,
			.make = [made = std::shared_ptr<const Shared>(shared)] { return std::static_pointer_cast<org::RenderPass>(std::make_shared<CompositePass>(made)); },
			// The commit chooses the execution, so record then.
			.atExecution = true } };
		a_client.commit = [this](const FrameAnchors::Point&) { Commit(); };
		a_client.sharedConstants = true;
	}

	void Commit()
	{
		const auto& ssgi = globals::features::screenSpaceGI;
		const auto groups = Util::RenderDispatchCount();
		auto execution = std::make_shared<Execution>();
		execution->program = programs[Util::IsInterior()][ssgi.loaded && ssgi.FrameSpecularGI()].Get();
		execution->groupsX = groups.x;
		execution->groupsY = groups.y;
		execution->normals = static_cast<std::uint32_t>(RenderGraph::Engine::Native::WorldPass::NormalsTarget()) == kNormalsTargets[1] ? 1u : 0u;
		shared->executions.Store(RenderGraph::RunGate::Current(), std::move(execution));
		gate->OpenDispatch(0, 1);
	}
};

DeferredComposite::DeferredComposite() = default;
DeferredComposite::~DeferredComposite() = default;

void DeferredComposite::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	state->QueuePrograms();
	state->client = RenderGraph::Frame::DeclareClient(kClientId, [made = state.get()](FrameAnchors::ClientDesc& a_client) {
		made->Make(a_client);
		return true;
	});
	impl = std::move(state);
	logger::info("[ORG] Deferred composite runs on the render graph");
}
