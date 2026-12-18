// Main commit warnings and setup log, always on, on the render thread.

#include "DrawsState.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "Observers.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	void LogFadeInputsVaried(const FadeInputsVaried& a_varied)
	{
		if (DrawsState::Get().fadeInputsVaried++ < 5)
			logger::info("[DCLF] the animation job's fade updates of frame {} had differing inputs; the first's stand for all", a_varied.frame);
	}

	void LogCullingSetup(const MainCullingSetup& a_setup)
	{
		auto& state = DrawsState::Get();
		const auto& shape = a_setup.shape;
		const auto& capture = a_setup.capture;
		if (!std::exchange(state.cullingSetupLogged, true))
			logger::info("[DCLF] culling setup: mode {}", shape.cullMode);
		// Both epochs must rasterise identically for the colour EQUAL depth test. A frame whose colour shape has another depth range than
		// its Z-prepass draws no opaque colour, so the target's clear shows where DCLF's objects are.
		if (a_setup.depthOnly) {
			state.zFrame = a_setup.frame;
			state.zDepthRange = { shape.minDepth, shape.maxDepth };
		} else if (state.zFrame == a_setup.frame && (state.zDepthRange[0] != shape.minDepth || state.zDepthRange[1] != shape.maxDepth) &&
				   state.depthRangeDiffers++ < 8) {
			logger::warn("[DCLF] frame {}: the colour epoch's depth range [{}, {}] is not the Z-prepass's [{}, {}]; its EQUAL test draws nothing", a_setup.frame,
				shape.minDepth, shape.maxDepth, state.zDepthRange[0], state.zDepthRange[1]);
		}
		if (state.epochLines[a_setup.depthOnly ? 1 : 0]++ % 480 != 0)
			return;
		// The culling ViewProj's z row.
		const auto& viewProj = a_setup.viewProj;
		logger::info("[DCLF] {} epoch: tables frame {} holding {} objects; render area {}x{}, depth range [{}, {}] (captured [{}, {}]), eye ({:.2f} {:.2f} {:.2f}), ViewProj z row ({:.6f} {:.6f} {:.6f} {:.6f})",
			a_setup.depthOnly ? "z-prepass" : "colour", a_setup.frame, a_setup.liveObjects, shape.width, shape.height, shape.minDepth, shape.maxDepth, capture.minDepth,
			capture.maxDepth, capture.eye.x, capture.eye.y, capture.eye.z, viewProj[8], viewProj[9], viewProj[10], viewProj[11]);
	}
}
