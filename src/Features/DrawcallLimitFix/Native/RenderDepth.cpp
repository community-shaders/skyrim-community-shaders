#include "Features/DrawcallLimitFix/Native/RenderDepth.h"

#include "EnginePorts/Skeleton/Skeleton.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/TerrainBlending.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Utils/Logging.h"

#include "Globals.h"
#include "State.h"

#include <cstdint>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		void DrawDepthPass(bool a_firstPerson, bool a_controlDriven)
		{
			ZoneScopedN("CS.Native.RenderDepth");
			const WorldPass::RenderDepthScope depthPass;
			// SetCurrentDepthStencilTarget(kMAIN, SRTM_CLEAR).
			Skeleton::ClearDepth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL);
			// The engine's accumulator calls are left out, because nothing registers into the depth accumulator. DCLF's depth epoch, committed
			// here, also draws the focus targets' stencil marks (stencil index + 1).
			sceneClient.depthPassDrawn();
			if (a_firstPerson && Scene::Current().firstPersonNode)
				DCLF::Features::FirstPerson::TakeDepthRange(a_controlDriven);
			// The pre-depth stage ends here at the latest. The engine's CopyResource(kPOST_ZPREPASS_COPY, the main depth) is the next stage's first pass.
			(void)::FrameAnchors::TapPoint(::RenderGraph::Frame::SegmentId::PreDepth);
			// The shadow state RenderDepth leaves is not written, since nothing after reads it.
		}
	}

	void RenderDepth(bool a_firstPerson, bool a_controlDriven)
	{
		// Terrain Blending's hook on the same call site never runs, because DCLF's hook does not call on. Without its work around the pass,
		// its blended depth, which features read as the scene's depth, would keep an old frame.
		if (globals::features::terrainBlending.loaded)
			globals::features::terrainBlending.AroundDepthPass(&DrawDepthPass, a_firstPerson, a_controlDriven);
		else
			DrawDepthPass(a_firstPerson, a_controlDriven);
	}

	void RenderShadowMasks()
	{
		// For a caster kept last frame (SE 528090 / AE 415035) alone the engine enters the call and draws nothing.
		const auto& frame = Scene::Current();
		if (!frame.sceneShadows)
			return;
		ZoneScopedN("CS.Native.RenderShadowMasks");
		// Renderer::SetClearColor(r, 0, 0, 0), with the sun's shadows off from SE 528095 / AE 415040.
		const float clear[4]{ frame.sunShadowsOff ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f };
		DCLF::Features::ShadowMask::DrawWorldMasks(clear);
		// The shadow state the masks leave is not written, since nothing after reads it. The game reads the current camera, which the game side
		// writes (Snapshot/SideEffects.cpp).
	}

	void RenderFirstPersonView()
	{
		ZoneScopedN("CS.Native.RenderFirstPersonView");
		DCLF::Features::FirstPerson::ExecuteColour();
		// The engine draws the glare's batch again on kMAIN, over first person. The glare reads its state and camera from CS's frame, as at
		// RenderWorld's points, so it needs their scopes.
		{
			const WorldPass::RenderWorldScope worldPass;
			const WorldPass::Scope glare(WorldPass::Point::SunGlare);
			DCLF::Features::Sky::SubmitGlare();
		}
	}
}
