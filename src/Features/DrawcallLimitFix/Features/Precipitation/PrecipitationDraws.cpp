// One client at the EngineDraws anchor draws the frame's rain and snow as one run. It is the sun stage's first step, and its pass records
// at execution.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "SceneRenderer/EngineAccess/Family/DrawPass.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ShaderBindings.h"

#include <format>
#include <optional>

namespace DCLF::Features::Precipitation::PrecipitationDraws
{
	namespace
	{
		constexpr const char* kShader = "Particle.hlsl";

		struct Traits
		{
			using Run = Precipitation::Run;
			using Block = Family::LitHeaders::Block;
			static constexpr const char* kDebugName = "Precipitation";
			static const DrawLatch& Constants(const Draw& a_draw) { return a_draw.latch; }
			static void Fill(Block& a_block, const Run& a_run, const org::LatchBlock& a_latch, const org::RunRef& a_at, std::uint32_t a_offset)
			{
				Family::LitHeaders::Fill<DrawConstants>(a_block, a_run.headerIndices, a_latch, a_at, a_offset);
			}
		};

		/** @brief The ENVCUBE pixel descriptors. Both stages take their defines. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (a_pixel && PrecipitationTechnique(a_descriptor))
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel });
		}

		struct DrawsState
		{
			Family::Client<Run> clients{ "precipitation" };
			Family::EngineDrawPrograms programs{ "precipitation", { .source = kShader,
																	  .languageVersion = L"2018",  // FXC's semantics: Particle.hlsl selects with vector ?: as FXC does
																	  .constantWords = ShaderBindings::Words<Family::LitHeaders::Block>(),
																	  .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Particle),
																	  .stagesOf = &StagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief Exporting an id that is not listed here is refused and logged once. */
		void ListInputs(Family::PublishedInputs& a_inputs)
		{
			using Colour = RE::RENDER_TARGET;
			using Depth = RE::RENDER_TARGET_DEPTHSTENCIL;
			a_inputs.Add(Family::RegisteredIdsAt(Family::LitHeaders::kRegisters));
			// The clouds' shade on the sun's light reads Physical Sky's shadow volume.
			a_inputs.Add(Family::RegisteredIdsAt(Integrations::PhysicalSky::kLatchedTextureRegisters));
			a_inputs.Add(Integrations::PhysicalSky::LatchedMediumIds());
			a_inputs.Add(VolumetricCloudsPasses::kVolAuxId);
			for (const auto depth : { Depth::kPOST_ZPREPASS_COPY, Depth::kMAIN_COPY, Depth::kPRECIPITATION_OCCLUSION_MAP })
				a_inputs.AddEngine(depth);
			a_inputs.AddEngine(Colour::kUNDERWATER_MASK);
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		auto client = std::make_shared<Family::DrawClient<Run>>();
		client->id = "cs.precipitation";
		client->segment = ::RenderGraph::Frame::SegmentId::Sun;
		client->order = 3;
		client->repeats = true;
		Family::DrawTargets targets;
		for (const auto target : kTargets)
			if (!targets.colours.emplace_back(FrameAnchors::EngineTexture(FrameAnchors::Colour(target))))
				::RenderGraph::Fatal("precipitation", std::format("colour target {} cannot be imported", target));
		targets.depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
		if (!targets.depth)
			::RenderGraph::Fatal("precipitation", "the main depth cannot be imported");
		ListInputs(client->inputs);
		namespace RF = ::RenderGraph::Frame;
		Family::DeclareDraws<Traits>(state.clients, Family::OnlyView::Only, client, RF::DependsOn(),
			[targets](const RF::Inputs&) -> std::optional<Family::DrawTargets> { return targets; });
	}

	Family::Client<Run>& Clients() { return GetState().clients; }
	Family::EngineDrawPrograms& Programs() { return GetState().programs; }
}

namespace DCLF::Features::Precipitation
{
	void InstallSetup()
	{
		Family::AddSetup("precipitation", &PrecipitationDraws::Setup);
	}
}
