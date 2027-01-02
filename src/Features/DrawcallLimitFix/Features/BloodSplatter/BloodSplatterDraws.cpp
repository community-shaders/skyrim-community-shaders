// One client at the EngineDraws anchor draws the latched draws into the finished scene (UiTargets' sceneTarget: the back buffer, or HDR
// Display's scene texture). It is the UI stage's first step, and its pass records at execution because the draws are only known then.

#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"

#include "SceneRenderer/EngineAccess/Family/DrawPass.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/UiTargets.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/ShaderBindings.h"

#include <optional>

namespace DCLF::Features::BloodSplatter::BloodSplatterDraws
{
	namespace
	{
		constexpr const char* kShader = "BloodSplatter.hlsl";

		/** @brief Must match BLOOD_SPLATTER_ORG_RESOURCES in BloodSplatter.hlsl. */
		struct BloodBlock
		{
			ShaderBindings::Latch draw;
		};
		static_assert(sizeof(BloodBlock) == 8, "BloodSplatter.hlsl's push block is 8 bytes");

		struct Traits
		{
			using Run = BloodSplatter::Run;
			using Block = BloodBlock;
			static constexpr const char* kDebugName = "BloodSplatter";
			static const DrawConstants& Constants(const Draw& a_draw) { return a_draw.constants; }
			static void Fill(BloodBlock& a_block, const Run&, const org::LatchBlock& a_latch, const org::RunRef& a_run, std::uint32_t a_offset)
			{
				a_block.draw = ShaderBindings::LatchOf(a_latch, a_run, a_offset);
			}
		};

		// Every pixel descriptor CS loads gets a program.
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (a_pixel)
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel });
		}

		struct DrawsState
		{
			Family::Client<Run> clients{ "blood splatter" };
			Family::EngineDrawPrograms programs{ "blood splatter", { .source = kShader,
																	   .constantWords = ShaderBindings::Words<BloodBlock>(),
																	   .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::BloodSplatter),
																	   .stagesOf = &StagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		auto client = std::make_shared<Family::DrawClient<Run>>();
		client->id = "cs.blood-splatter";
		client->segment = ::RenderGraph::Frame::SegmentId::Ui;
		client->order = 2;
		// The textures the flare's luminance may be in: its t3, which the post chain writes in turn.
		for (const auto id : ::RenderGraph::Engine::ImageSpace::AdaptedLuminanceIds())
			client->inputs.Add(id);
		namespace UiTargets = ::RenderGraph::Engine::UiTargets;
		if (!UiTargets::With(false).sceneTarget)
			::RenderGraph::Fatal("blood splatter", "the back buffer cannot be imported");
		namespace RF = ::RenderGraph::Frame;
		// A new swap chain image is the slot's next version and keeps the key. A revision that changes the target (HDR on or off) registers
		// the client again and waits for the UI stage's build, so a batch never meets a graph built for another target.
		Family::DeclareDraws<Traits>(state.clients, Family::OnlyView::Only, client, RF::DependsOn(RF::Vars::DisplaySize(), RF::Vars::HdrEnabled()),
			[](const RF::Inputs& a_in) -> std::optional<Family::DrawTargets> { return Family::DrawTargets{ .colours = { UiTargets::Current(a_in).sceneTarget } }; });
	}

	Family::Client<Run>& Clients() { return GetState().clients; }
	Family::EngineDrawPrograms& Programs() { return GetState().programs; }
}
