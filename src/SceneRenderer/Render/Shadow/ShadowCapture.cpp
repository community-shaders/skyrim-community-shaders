// Captures the shadow and occlusion views for the shadow epoch, on the render thread: each view's target, viewport, camera and
// constants, from DCLF's own camera. Also decides whether DCLF covers the frame's shadows.

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Render/Shadow/ShadowEpochs.h"
#include "Snapshot/EngineReads.h"

#include <OpenRenderGraph/Host/HostOptions.h>

namespace SceneRenderer
{
	namespace Draws
	{
		/** @brief DCLF's id for an engine rasterizer table entry, or 0 if the entry is out of range or empty. */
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

		/** @brief The depth format of the view's target. */
		void CaptureViewFormat(PendingView& a_view, std::uint32_t a_target)
		{
			if (auto* dsv = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].views[0]) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
				REX::W32::AsReal(dsv)->GetDesc(&dsvDesc);
				a_view.dsvFormat = dsvDesc.Format;
			}
		}

		/** @brief Sets the view's viewport in its slice and its eye from DCLF's camera. False if the target has no texture. */
		bool ApplyOwnViewport(PendingView& a_view, const DCLF::ShadowCameras::Camera& a_cascade, std::uint32_t a_target)
		{
			auto* texture = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].texture;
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

		/** @brief Sets the view's VS_PerFrame block and caster planes from DCLF's own camera. */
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

		/**
		 * @brief Draws a focus view over its whole slice. The engine uses a sub-rectangle that changes most frames, but placements are
		 * per slice. Folding the sub-rectangle into the projection puts casters on the same pixels.
		 */
		void FocusToSlice(PendingView& a_view, const DCLF::ShadowCameras::Camera& a_cascade, std::uint32_t a_target)
		{
			auto* texture = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils[a_target].texture;
			if (!texture)
				return;
			D3D11_TEXTURE2D_DESC desc{};
			REX::W32::AsReal(texture)->GetDesc(&desc);
			const float w = static_cast<float>(desc.Width), h = static_cast<float>(desc.Height);
			// The same rectangle as Renderer::UpdateViewPort, without rounding.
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

		/** @brief The view's camera from its shadow source, and what it decides of a_pending. Null when the source has none for it. */
		const DCLF::ShadowCameras::Camera* OwnCameraOf(const ShadowViews::View& a_view, std::uint32_t a_sceneFrame, PendingView& a_pending)
		{
			const auto source = Extensions::ShadowViewsSet().sourceOf[static_cast<std::size_t>(a_view.kind)][a_view.focus ? 1 : 0];
			if (source >= Api::ShadowSource::Count)
				return nullptr;
			Api::ShadowSourceCamera request{ a_view.light, a_view.descriptor, a_sceneFrame };
			const auto* own = Extensions::SourceCamera(source, request);
			a_pending.portalContext = own && own->valid ? own->portalContext : 0u;
			a_pending.parabolic = own && own->valid && own->parabolic;
			if (a_pending.parabolic) {
				a_pending.parabolicBack = own->parabolicBack;
				a_pending.parabolicBothSides = own->parabolicBothSides;
				a_pending.parabolicSphere = own->parabolicSphere;
				a_pending.parabolicPlane = own->parabolicPlane;
			}
			if (source == Api::ShadowSource::Focus) {
				a_pending.focusTarget = request.focusTarget;
				a_pending.focus = true;
			}
			return own;
		}
	}

	std::uint32_t IndirectDraws::ShadowViewCapacity()
	{
		// 0 means no view is drawn this frame.
		auto& engine = *impl->shadowEngine;
		if (!engine.SetupShadow() || engine.shadowPlacements.empty()) {
			LoadHold::NoteUndrawable(LoadHold::View::Shadow, "the shadow views have no resources or no placements");
			return 0;
		}
		// The frame's views take their placements' states, so the casters' states switch before any is captured.
		const auto culling = Extensions::FrameCasterCulling();
		engine.ApplyCasterStates({ .windowClip = Extensions::SunWindowClip(), .unculledReady = culling.ready, .unculled = culling.ready && culling.unculled });
		// The shadow maps were imported when the placements were built. The engine target set keeps their textures for the
		// session, so they are never replaced.
		if (Scene::FrameView::Get().NotDrawingYet())
			return 0;
		// Staged rebuilds do not count, because the attached graph keeps running. An unstaged one leaves the views undrawn.
		if (auto* host = RenderGraphRuntime::Get().Host(); !host || RenderGraphRuntime::Get().RebuildRequestedUnstaged()) {
			LoadHold::NoteUndrawable(LoadHold::View::Shadow, host ? "the shadow views wait for an unstaged graph rebuild" : "the shadow views have no graph host");
			return 0;
		}
		return UINT32_MAX;
	}

	void IndirectDraws::DecideShadowCoverage()
	{
		if (!impl->shadowEngine->shadow || impl->shadowEngine->shadowPlacements.empty())
			return;
		// The views are drawn once the shadow epoch is recorded and a shadow payload is installed.
		if (!impl->EpochCovered(EpochOfShape(ShapeKind::Shadow, kShadowShape)) || !impl->installedDraws || !impl->installedDraws->shadow) {
			ShadowViews::Get().SetDrawable(false);
			// A hold waits while the epoch is not recorded yet; outside one it is a tap error. A missing payload alone is
			// neither, since a scene with no casters has none.
			if (!impl->EpochCovered(EpochOfShape(ShapeKind::Shadow, kShadowShape)))
				LoadHold::NoteUndrawable(LoadHold::View::Shadow, "the shadow epoch is not recorded");
		}
	}

	void IndirectDraws::BeginShadowFrame()
	{
		if (ShadowViews::Get().Unrecorded())
			++impl->shadowUnrecorded;
		impl->shadowEngine->pendingViews.clear();
		impl->shadowEngine->heldViews = 0;
	}

	void IndirectDraws::HoldShadowView(std::uint32_t a_target, std::uint32_t a_slice)
	{
		using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
		const std::uint32_t targetIndex = a_target == T::kSHADOWMAPS_ESRAM ? 0u : a_target == T::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM ? 2u :
		                                                                                                                                 ~0u;
		auto& engine = *impl->shadowEngine;
		for (const auto& placement : engine.shadowPlacements)
			if (placement.target == targetIndex && placement.slice == a_slice && placement.slot - kFirstShadowViewSlot < 64)
				engine.heldViews |= 1ull << (placement.slot - kFirstShadowViewSlot);
	}

	void IndirectDraws::TraceShadowViews(std::vector<ShadowViewTrace>& a_out) const
	{
		for (const auto& view : impl->shadowEngine->pendingViews) {
			auto& out = a_out.emplace_back();
			out.viewId = view.viewId;
			out.renderMode = view.renderMode;
			out.targetIndex = view.targetIndex;
			out.slice = view.slice;
			out.x = view.x;
			out.y = view.y;
			out.width = view.width;
			out.height = view.height;
			out.casterClass = view.casterClass;
			out.cullPlaneMask = view.cullPlaneMask;
			out.slot = view.slot;
			out.rasterState = view.rasterState;
			out.minDepth = view.minDepth;
			out.maxDepth = view.maxDepth;
			out.eye = { view.eye.x, view.eye.y, view.eye.z };
			out.viewProj = view.viewProj;
			out.hasViewProj = view.hasViewProj;
			out.sunView = view.sunView;
			out.focus = view.focus;
		}
	}

	std::string IndirectDraws::CaptureShadowView(std::uint32_t a_viewId, std::uint32_t a_renderMode, const std::array<float, 2>& a_parabola)
	{
		const auto start = std::chrono::steady_clock::now();
		auto& engine = *impl->shadowEngine;
		if (!DrawPipelines::Get().Enabled() || !TicketUtilityShader() || !engine.SetupShadow())
			return "the shadow resources or the Utility shader are not set up";
		// The scene tables are not read here. ExecuteShadowFrame checks them.
		const auto* shadowView = ShadowViews::Get().At(a_viewId);
		if (!shadowView)
			return "the frame's shadow view list does not hold it";
		if (!shadowView->covered)
			return "the light selection dropped it, or no shadow source draws its kind";
		// The target is predicted. A cascade's first capture each frame is its volumetric copy.
		const bool copyDraw = ShadowViews::Get().NextCapture(a_viewId) == 0 && shadowView->volumetricCopy;
		const std::uint32_t target = copyDraw ? static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM) : shadowView->drawTarget;
		const std::uint32_t slice = shadowView->drawSlice;
		const std::uint32_t targetIndex = target == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM                     ? 0u :
		                                  target == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS                           ? 1u :
		                                  target == RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM ? 2u :
		                                                                                                                     ~0u;
		// The volumetric copy holds only volumetric-only casters, batch group 15 with flag 0x100.
		const bool volumetricCopy = target == RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM;
		if (targetIndex == ~0u || !engine.ImportShadowDepth(targetIndex, target))
			return fmt::format("the {} view draws into depth target {} slice {}, which is no shadow map the epoch imports", ShadowViews::KindName(shadowView->kind), target,
				slice);

		Draws::PendingView view;
		view.viewId = a_viewId;
		view.renderMode = a_renderMode;
		view.modeIndex = a_renderMode - kFirstShadowMode;
		view.targetIndex = targetIndex;
		view.slice = slice;
		view.casterClass = volumetricCopy ? 1u : 0u;
		view.sunView = shadowView->kind == ShadowViews::Kind::Directional && !shadowView->focus;
		CaptureViewFormat(view, target);
		const auto* camera = OwnCameraOf(*shadowView, Scene::FrameView::Get().SceneStep(), view);
		if (!camera || !ApplyOwnViewport(view, *camera, target))
			return fmt::format("its {} source has no camera for it", ShadowViews::KindName(shadowView->kind));
		view.sunEntry = view.sunView && !camera->wholeBox;
		// A focus view draws over its whole slice. See FocusToSlice.
		if (shadowView->focus)
			if (auto* texture = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetDepthStencilData().depthStencils[target].texture) {
				D3D11_TEXTURE2D_DESC desc{};
				REX::W32::AsReal(texture)->GetDesc(&desc);
				view.x = 0;
				view.y = 0;
				view.width = desc.Width;
				view.height = desc.Height;
			}
		// The view must match a placement's mode and be the only view there this frame. It draws with the placement's rasterizer state.
		const std::size_t index = engine.PlacementOf(view);
		const auto* placement = index != SIZE_MAX ? &engine.shadowPlacements[index] : nullptr;
		const char* defect = !placement ? "no placement is there" : placement->modeIndex != view.modeIndex                                                                            ? "the placement there has another mode" :
		                                                        std::ranges::any_of(engine.pendingViews, [&](const PendingView& a_other) { return a_other.slot == placement->slot; }) ? "another view of the frame draws there" :
		                                                                                                                                                                                nullptr;
		if (defect)
			return fmt::format("the {} view draws into target {} slice {} at ({} {}) {}x{}: {}", ShadowViews::KindName(shadowView->kind), targetIndex, slice, view.x, view.y,
				view.width, view.height, defect);
		view.slot = placement->slot;
		view.rasterState = placement->rasterState;
		// PerTechnique (b0). c2 is unused, since records are absolute and Utility.hlsl subtracts the view's CameraPosAdjust.
		view.viewBlock[4] = a_parabola[0] != 0.0f ? 1.0f / a_parabola[0] : 0.0f;
		view.viewBlock[5] = a_parabola[1];
		// c2.w: the sun trace's slot bits (SetShadowTraceBits), 0 outside a shot set and the map watch.
		view.viewBlock[11] = static_cast<float>(shadowTraceBits);
		ApplyOwnCamera(view, *camera);
		// Must come after ApplyOwnCamera.
		if (shadowView->focus)
			FocusToSlice(view, *camera, target);
		engine.pendingViews.push_back(std::move(view));
		++shadowStats.views;
		shadowStats.captureMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		return {};
	}

	bool ShadowEngine::PlaceOcclusion(std::uint32_t a_view)
	{
		const std::uint32_t rasterState = EngineRasterStateId(0, 1, 0, 0, kOcclusionRenderMode);
		ID3D11Texture2D* texture = nullptr;
		ID3D11DepthStencilView* dsv = nullptr;
		// The map draws into its own target: the sky map into Skylighting's texture, which native never puts in depth target 10.
		if (!rasterState || !ImportOcclusionTarget(a_view, texture, dsv))
			return false;
		const std::uint32_t mode = OcclusionModeOf(a_view);
		readyModes[mode] = true;
		if (const auto& states = readyStates[mode].Of(false); !std::binary_search(states.begin(), states.end(), rasterState))
			readyStates[mode].Add(rasterState, false);
		auto& view = occlusion[a_view].view;
		view = {};
		view.viewId = ~0u;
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
		NoteCapability(false, fmt::format("{} occlusion maps placed", placed));
	}

	void IndirectDraws::OcclusionView(std::uint32_t a_view, const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port)
	{
		// Builds DCLF's view from the map's camera, which the capture (the mask) or Skylighting (the sky map) computed.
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
