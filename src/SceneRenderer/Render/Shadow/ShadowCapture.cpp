// Captures the shadow epoch's views from DCLF's own cameras, on the render thread, and decides whether DCLF covers the frame's shadows.

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Handoff/ShadowView.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Render/Shadow/ShadowEpochs.h"
#include "Snapshot/EngineReads.h"

namespace SceneRenderer
{
	namespace Draws
	{
		/** @brief 0 if the entry is out of range or empty. */
		std::uint32_t EngineRasterStateId(std::uint32_t a_fill, std::uint32_t a_cull, std::uint32_t a_bias, std::uint32_t a_scissor, std::uint32_t a_renderMode)
		{
			if (a_fill >= 2 || a_cull >= 3 || a_bias >= 12 || a_scissor >= 2)
				return 0;
			auto* engineState = EngineRasterStates()[a_fill][a_cull][a_bias][a_scissor];
			if (!engineState)
				return 0;
			D3D11_RASTERIZER_DESC desc{};
			engineState->GetDesc(&desc);
			return DrawPipelines::Get().ShadowRasterStateId(desc, a_renderMode);
		}

		void CaptureViewFormat(PendingView& a_view, std::uint32_t a_target)
		{
			if (auto* dsv = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].views[0]) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
				REX::W32::AsReal(dsv)->GetDesc(&dsvDesc);
				a_view.dsvFormat = dsvDesc.Format;
			}
		}

		/** @brief False if the target has no texture. */
		bool ApplyOwnViewport(PendingView& a_view, const DCLF::ShadowCameras::Camera& a_cascade, std::uint32_t a_target)
		{
			auto* texture = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].texture;
			if (!texture)
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			REX::W32::AsReal(texture)->GetDesc(&desc);
			const auto port = DCLF::ShadowCameras::Viewport(a_cascade.port, desc.Width, desc.Height);
			const RE::NiPoint3 eye{ a_cascade.eye[0], a_cascade.eye[1], a_cascade.eye[2] };
			a_view.x = port[0];
			a_view.y = port[1];
			a_view.width = port[2];
			a_view.height = port[3];
			a_view.minDepth = 0.0f;
			a_view.maxDepth = 1.0f;
			a_view.eye = eye;
			return true;
		}

		void ApplyOwnCamera(PendingView& a_view, const DCLF::ShadowCameras::Camera& a_cascade)
		{
			std::array<std::byte, DCLF::ShadowCameras::kBlockBytes> block{};
			DCLF::ShadowCameras::Block(a_cascade, block.data());
			const auto* mine = reinterpret_cast<const float*>(block.data());
			std::memcpy(a_view.perFrame.data(), block.data(), block.size());
			a_view.perFrameBytes = static_cast<std::uint32_t>(block.size());
			std::memcpy(a_view.viewProj.data(), mine + 32, sizeof(float) * 16);
			a_view.hasViewProj = true;
			for (std::uint32_t q = 0; q < 6; ++q)
				for (std::uint32_t i = 0; i < 4; ++i)
					a_view.cullPlanes[q][i] = a_cascade.caster.plane[q][i];
			a_view.cullPlaneMask = a_cascade.caster.mask;
		}

		/** @brief The engine draws a focus view into a sub-rectangle that changes most frames, but placements are per slice. So the projection
		 * takes the sub-rectangle, which puts casters on the same pixels. */
		void FocusToSlice(PendingView& a_view, const DCLF::ShadowCameras::Camera& a_cascade, std::uint32_t a_target)
		{
			auto* texture = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].texture;
			if (!texture)
				return;
			D3D11_TEXTURE2D_DESC desc{};
			REX::W32::AsReal(texture)->GetDesc(&desc);
			const float w = static_cast<float>(desc.Width), h = static_cast<float>(desc.Height);
			// As Renderer::UpdateViewPort, without rounding.
			const auto& port = a_cascade.port;
			const float sx = port[0] * w, sy = (1.0f - port[2]) * h, sw = (port[1] - port[0]) * w, sh = (port[2] - port[3]) * h;
			const float ax = sw / w, bx = (sw + 2.0f * sx) / w - 1.0f;
			const float ay = sh / h, by = 1.0f - (sh + 2.0f * sy) / h;
			auto* block = reinterpret_cast<float*>(a_view.perFrame.data());
			for (const std::uint32_t c : { 4u, 8u, 12u }) {
				float* row0 = block + c * 4;
				float* row1 = row0 + 4;
				const float* row3 = row0 + 12;
				for (std::uint32_t i = 0; i < 4; ++i) {
					row0[i] = ax * row0[i] + bx * row3[i];
					row1[i] = ay * row1[i] + by * row3[i];
				}
			}
			std::memcpy(a_view.viewProj.data(), block + 32, sizeof(float) * 16);
		}

		/** @brief The index of depth target a_target in the epoch's shadow maps, or ~0u. */
		std::uint32_t ShadowTargetIndex(std::int32_t a_target)
		{
			using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
			return a_target == static_cast<std::int32_t>(T::kSHADOWMAPS_ESRAM) ? 0u : a_target == static_cast<std::int32_t>(T::kSHADOWMAPS) ? 1u :
			                                                                                                                                  ~0u;
		}
	}

	void IndirectDraws::DecideShadowCoverage(std::uint32_t a_views)
	{
		auto& engine = *impl->shadowEngine;
		engine.wantedViews = a_views;
		engine.drawsViews = false;
		engine.drawnSlices = {};
		if (!engine.SetupShadow() || engine.shadowPlacements.empty()) {
			LoadHold::NoteUndrawable(LoadHold::View::Shadow, "the shadow views have no resources or no placements");
			return;
		}
		// Before any view is captured, since the views take their placements' states.
		const auto& casters = Extensions::SunCasters();
		const auto culling = casters.culling ? casters.culling() : Extensions::CasterCulling{};
		engine.ApplyCasterStates({ .windowClip = casters.windowClip, .unculledReady = culling.ready, .unculled = culling.ready && culling.unculled });
		// The engine target set keeps the maps' textures for the session.
		if (Scene::FrameView::Get().NotDrawingYet())
			return;
		if (!RenderGraphRuntime::Get().Host()) {
			LoadHold::NoteUndrawable(LoadHold::View::Shadow, "the shadow views have no graph host");
			return;
		}
		const bool recorded = impl->EpochCovered(EpochOfShape(ShapeKind::Shadow, kShadowShape));
		if (!recorded || !impl->InstalledDraws() || !impl->InstalledDraws()->shadow) {
			// Outside a hold this is a tap error. A missing payload alone is not, since a scene with no casters has none.
			if (!recorded)
				LoadHold::NoteUndrawable(LoadHold::View::Shadow, "the shadow epoch is not recorded");
			return;
		}
		engine.drawsViews = true;
	}

	bool IndirectDraws::DrawsShadowViews() const { return impl->shadowEngine->drawsViews; }

	bool IndirectDraws::DrewShadowSlice(std::int32_t a_target, std::uint32_t a_slice) const
	{
		const auto target = Draws::ShadowTargetIndex(a_target);
		return target != ~0u && a_slice < 64 && ((impl->shadowEngine->drawnSlices[target] >> a_slice) & 1);
	}

	void IndirectDraws::BeginShadowFrame()
	{
		impl->shadowEngine->pendingViews.clear();
	}

	std::string IndirectDraws::CaptureShadowView(const ShadowView& a_view)
	{
		auto& engine = *impl->shadowEngine;
		if (!DrawPipelines::Get().Enabled() || !TicketUtilityShader() || !engine.SetupShadow())
			return "the shadow resources or the Utility shader are not set up";
		// ExecuteShadowFrame checks the scene tables.
		if (a_view.mode < kFirstShadowMode || a_view.mode >= kFirstShadowMode + kShadowModes)
			return "its render mode is not a shadow map's";
		const auto target = static_cast<std::uint32_t>(a_view.target);
		const std::uint32_t slice = a_view.slice;
		const std::uint32_t targetIndex = Draws::ShadowTargetIndex(a_view.target);
		if (targetIndex == ~0u || !engine.ImportShadowDepth(targetIndex, target))
			return fmt::format("the {} view draws into depth target {} slice {}, which is no shadow map the epoch imports", ShadowView::KindName(a_view.kind), a_view.target,
				slice);

		const auto& camera = a_view.camera;
		Draws::PendingView view;
		view.renderMode = a_view.mode;
		view.modeIndex = a_view.mode - kFirstShadowMode;
		view.targetIndex = targetIndex;
		view.slice = slice;
		view.sunView = a_view.kind == ShadowView::Kind::Directional && !a_view.focus;
		view.focus = a_view.focus;
		view.focusTarget = a_view.focusTarget;
		view.portalContext = camera.portalContext;
		view.parabolic = camera.parabolic;
		view.parabolicBack = camera.parabolicBack;
		view.parabolicBothSides = camera.parabolicBothSides;
		view.parabolicSphere = camera.parabolicSphere;
		view.parabolicPlane = camera.parabolicPlane;
		CaptureViewFormat(view, target);
		if (!camera.valid || !ApplyOwnViewport(view, camera, target))
			return fmt::format("the {} view has no camera", ShadowView::KindName(a_view.kind));
		if (a_view.focus)
			if (auto* texture = CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[target].texture) {
				D3D11_TEXTURE2D_DESC desc{};
				REX::W32::AsReal(texture)->GetDesc(&desc);
				view.x = 0;
				view.y = 0;
				view.width = desc.Width;
				view.height = desc.Height;
			}
		// It must match a placement's mode and be the only view there this frame.
		const std::size_t index = engine.PlacementOf(view);
		const auto* placement = index != SIZE_MAX ? &engine.shadowPlacements[index] : nullptr;
		const char* defect = !placement ? "no placement is there" : placement->modeIndex != view.modeIndex                                                                            ? "the placement there has another mode" :
		                                                        std::ranges::any_of(engine.pendingViews, [&](const PendingView& a_other) { return a_other.slot == placement->slot; }) ? "another view of the frame draws there" :
		                                                                                                                                                                                nullptr;
		if (defect)
			return fmt::format("the {} view draws into target {} slice {} at ({} {}) {}x{}: {}", ShadowView::KindName(a_view.kind), targetIndex, slice, view.x, view.y,
				view.width, view.height, defect);
		view.slot = placement->slot;
		view.rasterState = placement->rasterState;
		// PerTechnique (b0). Utility.hlsl subtracts the view's CameraPosAdjust, so c2 is unused.
		view.viewBlock[4] = a_view.parabola[0] != 0.0f ? 1.0f / a_view.parabola[0] : 0.0f;
		view.viewBlock[5] = a_view.parabola[1];
		ApplyOwnCamera(view, camera);
		// After ApplyOwnCamera.
		if (a_view.focus)
			FocusToSlice(view, camera, target);
		engine.pendingViews.push_back(std::move(view));
		++shadowStats.views;
		return {};
	}

	bool ShadowEngine::PlaceOcclusion(std::uint32_t a_view)
	{
		const std::uint32_t rasterState = EngineRasterStateId(0, 1, 0, 0, kOcclusionRenderMode);
		ID3D11Texture2D* texture = nullptr;
		ID3D11DepthStencilView* dsv = nullptr;
		// The sky map draws into Skylighting's texture, which is never in depth target 10.
		if (!rasterState || !ImportOcclusionTarget(a_view, texture, dsv))
			return false;
		const std::uint32_t mode = OcclusionModeOf(a_view);
		readyStates[mode] = { rasterState };
		auto& view = occlusion[a_view].view;
		view = {};
		view.renderMode = kOcclusionRenderMode;
		view.modeIndex = mode;
		view.targetIndex = OcclusionDepthTarget(a_view);
		view.slice = 0;
		view.rasterState = rasterState;
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		dsv->GetDesc(&dsvDesc);
		occlusion[a_view].dsvFormat = view.dsvFormat = dsvDesc.Format;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const auto port = DCLF::ShadowCameras::Viewport({ 0.0f, 1.0f, 1.0f, 0.0f }, desc.Width, desc.Height);
		view.x = port[0];
		view.y = port[1];
		view.width = port[2];
		view.height = port[3];
		view.minDepth = 0.0f;
		view.maxDepth = 1.0f;
		return true;
	}

	void ShadowEngine::PlaceOcclusionMaps()
	{
		bool all = true;
		std::uint32_t placed = 0;
		for (const auto map : Extensions::ShadowViewsSet().importOrder) {
			const auto v = static_cast<std::uint32_t>(map);
			if (!Extensions::OcclusionOn(v))
				continue;
			const bool one = PlaceOcclusion(v);
			placed += one ? 1u : 0u;
			all = all && one;
		}
		if (!all)
			return;
		occlusionPlaced = true;
		shadowHost.PostRevisionInputs();
		logger::info("[DCLF] {} occlusion maps placed", placed);
	}

	void IndirectDraws::OcclusionView(std::uint32_t a_view, const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port)
	{
		// The capture (the mask) or Skylighting (the sky map) computed the map's camera.
		auto& engine = *impl->shadowEngine;
		if (a_view >= kOcclusionViews || !Extensions::OcclusionOn(a_view) || !engine.SetupShadow() || !engine.PlaceOcclusion(a_view))
			return;
		auto& occlusion = engine.occlusion[a_view];
		auto& view = occlusion.view;
		DCLF::ShadowCameras::Camera camera;
		DCLF::ShadowCameras::CameraMatrices(a_world, a_frustum, a_port, camera);
		view.eye = { camera.eye[0], camera.eye[1], camera.eye[2] };
		DCLF::ShadowCameras::Block(camera, view.perFrame.data());
		view.perFrameBytes = DCLF::ShadowCameras::kBlockBytes;
		std::memcpy(view.viewProj.data(), reinterpret_cast<const float*>(view.perFrame.data()) + 32, sizeof(float) * 16);
		view.hasViewProj = true;
		occlusion.capturedFrame = Scene::FrameView::Get().SceneStep();
		impl->PostRevisionInputs();
	}

	std::vector<ShadowViewLayout> ShadowEngine::OcclusionLayouts() const
	{
		std::vector<ShadowViewLayout> out;
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			if (occlusion[v].view.rasterState)
				out.push_back(LayoutOf(occlusion[v].view, OcclusionSlot(v), OcclusionModeOf(v), OcclusionDepthTarget(v)));
		return out;
	}
}
