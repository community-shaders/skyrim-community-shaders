#include "EnginePorts/TonemapAnchor.h"
#include "Snapshot/EngineReads.h"

#include "Features/Effects11/ORG/ORGFxRuntime.h"
#include "Features/PostProcessing.h"
#include "Globals.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "State.h"

#include <rhi_helpers.h>

namespace RenderGraph::Engine
{
	namespace
	{
		/** @brief Guest mode. */
		TonemapTargets EngineTargets([[maybe_unused]] std::uint32_t a_input, [[maybe_unused]] std::uint32_t a_output)
		{
			TonemapTargets targets;
			const auto total = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kTOTAL);
			if (a_input >= total || a_output >= total)
				return targets;
			const auto& engine = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets;
			// An engine target with no memory is not named, so the tonemap outside CS's chain draws nothing there.
			const auto unbacked = [](std::uint32_t a_target) {
				if (!Engine::Targets::Unbacked(Engine::Targets::Colour(a_target)))
					return false;
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::info("[ORG] Tonemap anchor: the engine's tonemap names {}, which has no memory (the engine target set); the anchor names no target for it (logged once)",
						magic_enum::enum_name(static_cast<RE::RENDER_TARGET>(a_target)));
				return true;
			};
			if (engine[a_input].texture && engine[a_input].SRV && !unbacked(a_input)) {
				// The tonemap is after the upscale: kMAIN is at the render size, its display twin holds the scene.
				const auto twin = Engine::Targets::DisplayTwinOf(FrameAnchors::Colour(a_input));
				targets.input = twin ? twin : FrameAnchors::EngineTexture(FrameAnchors::Colour(a_input));
				D3D11_TEXTURE2D_DESC desc{};
				REX::W32::AsReal(engine[a_input].texture)->GetDesc(&desc);
				targets.inputFormat = rhi::helpers::ToRHI(desc.Format);
			}
			if (engine[a_output].texture && engine[a_output].RTV && !unbacked(a_output)) {
				targets.output = a_output == static_cast<std::uint32_t>(RE::RENDER_TARGETS::kFRAMEBUFFER) ? Engine::UiTargets::With(false).backBuffer :
				                                                                                           FrameAnchors::EngineTexture(FrameAnchors::Colour(a_output));
				D3D11_RENDER_TARGET_VIEW_DESC view{};
				REX::W32::AsReal(engine[a_output].RTV)->GetDesc(&view);
				targets.outputFormat = rhi::helpers::ToRHI(view.Format);
			}
			return targets;
		}
	}

	namespace
	{
		bool RunTonemapAnchor(std::uint32_t a_input, std::uint32_t a_output)
		{
			TonemapTargets targets;
			if (!ImageSpace::ChainTonemapTargets(targets))
				targets = EngineTargets(a_input, a_output);
			// Effects11 replaces the chain's tonemap step, so it reads and writes what that step does while CS's steps draw the chain: the
			// scene in kMAIN, and the final target the chain's later steps read. The engine's own targets there hold nothing CS's steps use.
			TonemapTargets fx = targets;
			if (!targets.chain && !ImageSpace::ChainSceneTargets(fx))
				fx = targets;
			// The FX runtime settles its passes before the anchor runs them.
			ORGFxRuntime::Get().Prepare(fx);
			if (globals::features::postProcessing.loaded)
				globals::features::postProcessing.BeforeTonemapAnchor(targets);
			return FrameAnchors::Run({ .anchor = FrameAnchors::Anchor::Tonemap, .input = static_cast<std::int32_t>(a_input), .output = static_cast<std::int32_t>(a_output) });
		}
	}

	void TonemapCallSite(std::uint32_t a_input, std::uint32_t a_output, const std::function<void(std::uint32_t)>& a_render)
	{
		auto* state = globals::state;
		const auto input = static_cast<RE::RENDER_TARGET>(a_input);
		const auto output = static_cast<RE::RENDER_TARGET>(a_output);
		// The ORG FX runtime, Post Processing's graph chain and the Tonemap anchor's epoch.
		RunTonemapAnchor(a_input, a_output);
		// Effects11 replaces the pass outright. HandlePostProcessing then fixes up the render-target state the pass would have set.
		if (state->HandlePostProcessing(input, output))
			return;
		auto& postProcessing = globals::features::postProcessing;
		const bool renderToUI = state->permutationData.RenderToUI;
		const bool previousFallback = state->IsPostProcessingFallback();
		const auto fallback = postProcessing.loaded ? postProcessing.PreProcess(input) : std::nullopt;
		state->SetPostProcessingFallback(fallback.has_value());
		// On failure the scene is still in its original target. Refraction may have routed it through kMAIN_COPY independently of
		// the hook input.
		a_render(fallback && *fallback != output ? static_cast<std::uint32_t>(*fallback) : a_input);
		if (renderToUI)
			state->SetPostProcessingFallback(previousFallback);
	}
}
