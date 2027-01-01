// FrameView's Prepass constants, the frame lighting and fog, on the render thread; and the projected textures, on the game half.

#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialSources.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/Zones.h"

namespace SceneRenderer::Scene
{
	static_assert(std::tuple_size_v<decltype(FrameView::FrameCapture::lighting)> == std::tuple_size_v<FrameLighting>);
	static_assert(std::is_same_v<decltype(FrameView::FrameCapture::fog), FrameFog>);

	void FrameView::RefreshFrameConstants()
	{
		DCLF_ZONE_NAMED(frameConstantsZone, "CS.DCLF.FrameConstants", true);
		if (!EngineShaders::Lighting())
			return;
		// The frame start's game half took it. A sample without a sun changes no lighting.
		if (const GeometryPort::PipelineFrame& portFrame = *FrameGlobals::Current().pipeline; portFrame.sun)
			GeometryPort::WriteFrameLighting(portFrame, frameCapture.lighting);
		if (const auto& inputs = FrameGlobals::Current().technique; inputs.fog)
			WriteFrameFog(inputs, frameCapture.fog);
	}

	FrameView::ProjectedTextures FrameView::ProjectedTextures::Of(const RE::BSGraphics::State* a_state)
	{
		// What BSLightingShader::SetupGeometry binds for a ProjectedUV pass (SE 100565, AE 107300), read from the start of
		// BSGraphics::State (SE 524998, AE 411479). DCLF takes all four even when projected normals are off.
		static_assert(kSlots[0] == 3 && kSlots[1] == 8 && kSlots[2] == 10 && kSlots[3] == 11);
		const auto* engineState = reinterpret_cast<RE::NiSourceTexture* const*>(a_state);
		if (!engineState)
			return {};
		constexpr std::array<std::size_t, 4> kStateIndex{ 1, 2, 3, 0 };
		ProjectedTextures seen{};
		for (std::size_t i = 0; i < kSlots.size(); ++i) {
			const auto* texture = engineState[kStateIndex[i]];
			const auto* renderer = texture ? texture->rendererTexture : nullptr;
			seen.views[i] = renderer ? reinterpret_cast<ID3D11ShaderResourceView*>(renderer->resourceView) : nullptr;
			if (!seen.views[i])
				return {};
		}
		seen.valid = true;
		return seen;
	}

	void FrameView::CaptureProjectedTextures()
	{
		const auto seen = ProjectedTextures::Of(CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton()));
		if (!seen.valid)
			return;
		if (const auto posted = channels.projectedPosted.Read(); posted && std::ranges::equal(posted->views, seen.views, {}, [](const auto& a_view) { return a_view.get(); }))
			return;
		// Each view is referenced here, where the engine holds it, so it outlives the scene work's request.
		auto capture = std::make_shared<SharedBindings::ProjectedCapture>();
		for (std::size_t i = 0; i < seen.views.size(); ++i)
			capture->views[i].copy_from(seen.views[i]);
		channels.projectedPosted.Publish(std::move(capture));
	}
}
