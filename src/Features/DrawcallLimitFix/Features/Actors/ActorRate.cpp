// Keeps off-screen actors animating at full rate when they cast a shadow. A high actor the pre-cull left kNotVisible does so only if its skin
// property holds this frame's gFrameCounter (AE 38054 +0x9F), which only the engine's depth and shadow registrations write, and DCLF replaces
// those. So every high actor whose bound lies in one of the last scene frame's shadow views is stamped, on the main thread at Main::Update's
// entry, when no job runs. The sun's cascades come from the render side, fitted to its drawn cameras (PostDrawnSun).

#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/ShadowCameras.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::Actors
{
	namespace
	{
		// The same on SE 1.5.97, AE 1.6.1170, AE 1.7.104 and GOG.
		constexpr std::size_t kMiddleHighSkinProperty = 0x178;  // MiddleHighProcessData's, which Actor::ModifyAnimationUpdateData reads
		constexpr std::size_t kPropertyStamp = 0x80;            // BSShaderProperty::lastAccumulatedFrameCount

		/** @brief The full-frustum cull's planes and each cascade's. */
		struct DrawnSun
		{
			ShadowCameras::Planes fullFrustum;
			std::vector<ShadowCameras::Planes> cascades;
		};
		/** @brief The newest render's. The render thread posts, the main thread takes. */
		auto& Drawn()
		{
			static org::async::LatestSlot<DrawnSun> drawn;
			return drawn;
		}

		DrawnSun PlanesOf(const Shadows::Sun::SunFrame& a_board)
		{
			DrawnSun drawn;
			drawn.fullFrustum = a_board.fullFrustum;
			for (std::uint32_t i = 0; i < a_board.count && i < Shadows::Sun::SunFrame::kMaxCascades; ++i)
				if (const auto& cascade = a_board.cascades[i]; cascade.valid)
					drawn.cascades.push_back(cascade.cull);
			return drawn;
		}

		bool Inside(const ShadowCameras::Planes& a_planes, const RE::NiBound& a_bound)
		{
			return ShadowCameras::SphereInside({ a_bound.center.x, a_bound.center.y, a_bound.center.z }, a_bound.radius, a_planes);
		}

		void UpdateActorRate()
		{
			auto* lists = CS_ENGINE_READ(Data, RE::ProcessLists::GetSingleton());
			if (!lists)
				return;
			const std::uint32_t counter = Engine::Global<std::uint32_t>(Engine::Address::kFrameCounter);
			const std::uint32_t sceneFrame = Scene::FrameView::Get().SceneStep();
			const auto& sun = Shadows::Sun::SunBoard();
			std::vector<DrawnSun> suns;
			if (auto drawn = Drawn().Take())
				suns.push_back(std::move(*drawn));
			if (sun.valid && sun.sceneFrame == sceneFrame)
				suns.push_back(PlanesOf(sun));
			// Each local view of this step's light set, with its light's position and radius (radius 0: none).
			std::vector<std::pair<const ShadowCameras::Camera*, std::array<float, 4>>> locals;
			const auto lights = Shadows::Native::LastSet();
			if (lights && lights->sceneFrame == sceneFrame)
				for (const auto& light : lights->lights)
					for (const auto& view : light.views)
						if (light.kind != Shadows::Native::LightKind::Directional && !view.focus && view.camera.valid)
							locals.push_back({ &view.camera, { light.position[0], light.position[1], light.position[2], light.hasNiLight ? light.radius : 0.0f } });
			// The cascade culls only see what the full-frustum cull kept.
			const auto inBoard = [](const DrawnSun& a_drawn, const RE::NiBound& a_bound) {
				return Inside(a_drawn.fullFrustum, a_bound) &&
				       std::ranges::any_of(a_drawn.cascades, [&](const auto& a_planes) { return Inside(a_planes, a_bound); });
			};
			for (const auto& handle : lists->highActorHandles) {
				const auto actor = handle.get();
				if (!actor)
					continue;
				const auto* process = actor->GetActorRuntimeData().currentProcess;
				const auto* middleHigh = process ? process->middleHigh : nullptr;
				auto* property = middleHigh ? Engine::At<std::byte*>(middleHigh, kMiddleHighSkinProperty) : nullptr;
				auto* root = actor->Get3D2();
				if (!property || !root)
					continue;
				const auto& bound = root->worldBound;
				const bool inSun = std::ranges::any_of(suns, [&](const DrawnSun& a_sun) { return inBoard(a_sun, bound); });
				bool inLocal = false;
				if (!inSun)
					for (const auto& [view, sphere] : locals) {
						// Point lights have no cull planes.
						if (view->cull.mask) {
							inLocal = Inside(view->cull, bound);
						} else if (sphere[3] > 0.0f) {
							const float dx = bound.center.x - sphere[0], dy = bound.center.y - sphere[1], dz = bound.center.z - sphere[2];
							const float reach = sphere[3] + bound.radius;
							inLocal = dx * dx + dy * dy + dz * dz <= reach * reach;
						}
						if (inLocal)
							break;
					}
				if (inSun || inLocal)
					std::atomic_ref<std::uint32_t>(Engine::At<std::uint32_t>(property, kPropertyStamp)).store(counter, std::memory_order_relaxed);
			}
		}
	}

	void PostDrawnSun(const Shadows::Sun::SunFrame& a_board)
	{
		Drawn().Post(std::make_unique<DrawnSun>(PlanesOf(a_board)));
	}

	void RegisterActorRate(Api::InstallContext& a_context)
	{
		// After the fade writes.
		a_context.RegisterOwnedRootsObserver({ .afterWrites = &UpdateActorRate });
	}
}
