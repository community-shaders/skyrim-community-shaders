#include "Features/DrawcallLimitFix/Native/RenderWorld.h"

#include "Deferred.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/ViewAtmosphere.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/WorldPass.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Snapshot/Publication.h"
#include "Utils/Logging.h"

#include "Globals.h"
#include "State.h"

namespace RenderGraph::Engine::Native
{
	namespace
	{
		/** @brief The pre-resolve (SE 99938, AE 106583) for the main accumulator. */
		void PreResolve()
		{
			{
				const WorldPass::ShiftWindow window;
				globals::deferred->WorldStart();
			}
			DCLF::Features::Sky::MainBatch();  // outside a depth shift window
			const WorldPass::ShiftWindow window;
			globals::deferred->WorldOpaqueEnd();
			// The water mask block (SE +0x3C5, AE +0x3B4).
			Skeleton::ClearDepth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, D3D11_CLEAR_STENCIL);
			DCLF::Features::Water::NativeMaskBatch();
			ImageSpace::NativeReflections();
		}

		/**
		 * @brief The main pass's blended draw point (SE 99939 +0x54 / +0x551, AE 106584 +0x51 / +0x543). The deferred and water stage commits here
		 * every world frame, also when the forward epoch has nothing to draw.
		 */
		void BlendedDraw()
		{
			// The forward epoch draws the hosts after it.
			DCLF::Features::MenuViews::DrawWorldBlockOut();
			(void)::FrameAnchors::TapPoint(::RenderGraph::Frame::SegmentId::Deferred);
			if (::SceneRenderer::IndirectDraws::Get().SubmitForward())
				::RenderGraph::Engine::PostChain::NoteRefractionDrawn();
		}

		/** @brief The post-resolve (SE 99939, AE 106584) for the main accumulator. */
		void PostResolve(bool a_firstPerson)
		{
			const WorldPass::ShiftWindow window;
			// Under water, the blended draw comes before the water.
			const bool underwater = WorldPass::Underwater() == 2;
			// The blended draw ends with the engine's grouped alphas, whose rain and snow CS draws from the frame ticket.
			if (underwater) {
				BlendedDraw();
				DCLF::Features::Precipitation::NativePrecipitation();
			}
			// SetRenderTarget(0, kMAIN, SRTM_FORCE_COPY_RESTORE) with kMAIN bound copies it into its copy.
			Skeleton::CopyMain();
			const bool blend = WorldPass::WaterBlendRuns();
			WorldPass::SetRawWater(blend);
			DCLF::Features::Water::NativeSurfaceBatch();
			if (blend)
				ImageSpace::NativeWaterBlend();
			globals::features::viewAtmosphere.CompositeAfterWater();
			// The engine's state flush clears kMAIN_ONLY_ALPHA and the TAA mask here when ImageSpaceManager +0x168's effect
			// (ApplyReflections) is active. CS keeps that effect off on the game side (Snapshot/SideEffects), so the mask is cleared with
			// kMAIN before the world instead (Native/RenderScene, ClearWorldTargets).
			if (!underwater) {
				BlendedDraw();
				DCLF::Features::Precipitation::NativePrecipitation();
			}
			// RenderBatches(0x5C006072). First person draws the glare in RenderFirstPersonView instead.
			if (!a_firstPerson) {
				const WorldPass::Scope glare(WorldPass::Point::SunGlare);
				DCLF::Features::Sky::SubmitGlare();
			}
		}
	}

	void RenderWorld()
	{
		ZoneScopedN("CS.Native.RenderWorld");
		const WorldPass::RenderWorldScope worldPass;
		// Not written: the render mode (411475, 7 for the world), read only by the engine's RenderSSAO and effect shader setup, which
		// do not run, and the reflections' camera (415299), which Main::RenderScene already set to this camera.
		// Sun::UpdateOcclusionQueries is not called: the game side takes the sun query's answer in its capture (Sky's SunQuery.cpp).
		PreResolve();
		ImageSpace::RenderWorldImageSpace();
		PostResolve(Scene::Current().firstPerson);
		// The shadow state the resolve functions leave is not written, since no engine code after reads it (the post chain sets every target).
		// ClearItemsList and RenderFirstPersonView_End are not called: nothing registers into the main accumulator, so its lists are empty.
		// Sun::SubmitOcclusionQuery(1, ...), tagged with the snapshot it is drawn for.
		if (const auto& snapshot = Snapshot::Current())
			DCLF::Features::Sky::SubmitSunQuery(snapshot->id);
		// Main::RenderWorld's clears of 414748 and 414749 are not made, since nothing reads those.
	}
}
