#include "EnginePorts/TonemapAnchor.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "Features/Effects11.h"
#include "Features/Effects11/Passes/FxRuntime.h"
#include "Features/PostProcessing.h"
#include "Features/PostProcessing/PostProcessingPasses.h"
#include "Globals.h"
#include "State.h"

#include <rhi_helpers.h>

namespace RenderGraph::Engine
{
	namespace
	{
		/** @brief When CS's chain draws no tonemap. */
		TonemapTargets EngineTargets(std::uint32_t a_input, std::uint32_t a_output)
		{
			TonemapTargets targets;
			// Unknown for a target the engine never made, or that has no memory.
			const auto formatOf = [](std::uint32_t a_target) {
				const auto colour = Engine::Targets::Colour(a_target);
				const auto format = rhi::helpers::ToRHI(Engine::Targets::ViewFormat(colour));
				if (format == rhi::Format::Unknown || !Engine::Targets::Unbacked(colour))
					return format;
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::info("[ORG] Tonemap anchor: the engine's tonemap names {}, which has no memory (the engine target set); the anchor names no target for it (logged once)",
						magic_enum::enum_name(static_cast<RE::RENDER_TARGET>(a_target)));
				return rhi::Format::Unknown;
			};
			targets.inputFormat = formatOf(a_input);
			if (targets.inputFormat != rhi::Format::Unknown) {
				// After the upscale the display twin holds the scene, not kMAIN.
				const auto twin = Engine::Targets::DisplayTwinOf(FrameAnchors::Colour(a_input));
				targets.input = twin ? twin : FrameAnchors::EngineTexture(FrameAnchors::Colour(a_input));
			}
			targets.outputFormat = formatOf(a_output);
			if (targets.outputFormat != rhi::Format::Unknown)
				targets.output = a_output == static_cast<std::uint32_t>(RE::RENDER_TARGETS::kFRAMEBUFFER) ? Engine::UiTargets::With(false).backBuffer :
				                                                                                            FrameAnchors::EngineTexture(FrameAnchors::Colour(a_output));
			return targets;
		}
	}

	bool TonemapCallSite(std::uint32_t a_input, std::uint32_t a_output)
	{
		TonemapTargets targets;
		if (!ImageSpace::ChainTonemapTargets(targets))
			targets = EngineTargets(a_input, a_output);
		// Effects11 replaces the chain's tonemap step, so it reads and writes that step's images while CS's steps draw the chain, not the
		// engine's targets.
		TonemapTargets fx = targets;
		if (!targets.chain && !ImageSpace::ChainSceneTargets(fx))
			fx = targets;
		// Before the anchor runs its passes.
		FxRuntime::Get().Prepare(fx);
		if (globals::features::postProcessing.loaded)
			PostProcessingPasses::Get().BeforeTonemap(targets);
		FrameAnchors::Run(FrameAnchors::Anchor::Tonemap);

		auto* state = globals::state;
		if (state->GetTonemapOwner() == State::TonemapOwner::kEffects11 && globals::features::effects11.ReplacedTonemapperThisFrame())
			return false;
		state->PublishTonemapOwner();
		return true;
	}
}
