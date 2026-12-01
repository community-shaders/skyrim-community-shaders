// MenuViews: the menu scene renders as DCLF views (on in graph mode).

#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Scaleform/Scaleform.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"

#include "Features/DrawcallLimitFix/Core/Handoff/PassCapture.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"

#include "RenderGraph/Switches.h"

#include <atomic>
#include <string>

namespace DCLF::Features::MenuViews
{
	namespace
	{
		/**
		 * @brief UI3DSceneManager::Render (SE 51855, AE 52727). Its registrations are no world view's, so a load's hold leaves them to the engine.
		 */
		struct Menu3DRender
		{
			static DWORD thunk(RE::UI3DSceneManager* a_manager, int a_scheme, RE::NiCamera* a_camera, bool a_arg4)
			{
				RenderGraph::Engine::Scaleform::NoteOtherUiWork("a menu scene");
				// A scheme CS draws natively: the engine's function is not entered.
				if (a_manager) {
					const auto current = static_cast<std::int32_t>(a_manager->currentlightScheme);
					if (Scenes::Native::Owns(current) && (a_scheme == 0 || a_scheme == current))
						return Scenes::Native::Render(a_manager, a_scheme, a_camera, a_arg4);
				}
				PassCapture::MenuSceneScope menuScene;
				return func(a_manager, a_scheme, a_camera, a_arg4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief LocalMapRenderer::Render (SE 16094, AE 16335): the local map's land, objects and fog of war. Native draws it from the scene
		 * (Scenes::Native::RenderLocalMap) and the engine's function is not entered; guest keeps the engine's render with its batches latched.
		 */
		struct LocalMapRender
		{
			static void thunk(void* a_renderer)
			{
				RenderGraph::Engine::Scaleform::NoteOtherUiWork("the local map's render");
				if (::RenderGraph::Engine::Native::Active()) {
					Scenes::Native::RenderLocalMap(a_renderer);
					return;
				}
				PassCapture::MenuSceneScope menuScene;
				func(a_renderer);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The menu scenes' scopes for a load's hold, whether or not the menu scenes are on. */
		void InstallSceneHooks()
		{
			stl::detour_thunk<Menu3DRender>(REL::RelocationID(51855, 52727));
			stl::detour_thunk<LocalMapRender>(REL::RelocationID(16094, 16335));
			if (!Menu3DRender::func.address() || !LocalMapRender::func.address())
				logger::warn(
					"[DCLF] menu views: a menu scene detour did not attach (menu 3D {}, local map {}); a load's hold withholds that scene's "
					"world-class passes, and the flush latch skips its draws",
					Menu3DRender::func.address() != 0, LocalMapRender::func.address() != 0);
		}

		/** @brief CS_DCLF_WORLD_MEMBRANES as read at install: 0 off, 1 guest only, 2 guest and native (live reads). */
		std::uint32_t g_worldMembranes = 0;

		void Install(Api::InstallContext& a_context)
		{
			// Off by default. The port reads the scene graph and the effect data at the render point. Guest renders on the game thread, so
			// that is safe there. Native renders on CS's render thread while the game thread runs, so "1" leaves native out until the
			// port reads game-half captured data (membrane.md, "Native capture"); "live" draws in native too, with racy reads, to test.
			const auto worldMembranes = a_context.RegisterSwitch({ .name = "CS_DCLF_WORLD_MEMBRANES", .kind = Api::SwitchKind::Feature, .reduced = Api::SwitchReduced::Never,
				.description = "0 (default): graph modes draw no world membranes; 1: CS draws them (enchantment glows, hit shaders, Detect Life) in guest, "
							   "after the deferred composite; live: in native too, reading the scene graph live on the render thread (a race, for tests only)",
				.after = "CS_DCLF_EFFECT_RIGID_SKINS" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_WORLD_MEMBRANES_DUMP", .kind = Api::SwitchKind::Diagnostic,
				.description = "N: the log gives every draw's latched constants and the frame rows of the first frame with N world membrane draws or more",
				.after = "CS_DCLF_WORLD_MEMBRANES" });
			const auto& value = SwitchValue(worldMembranes);
			g_worldMembranes = value == "1" ? 1u : value == "live" ? 2u : 0u;
			InstallSceneHooks();
			Scenes::InstallHooks();
		}
	}

	namespace
	{
		void Preflight()
		{
			Scenes::PreflightHooks();
		}

		std::string Status()
		{
			return std::string("menu scenes: ") + Scenes::SceneDraws::Status();
		}
	}

	bool Menu3DEnabled()
	{
		static const bool enabled = ::RenderGraph::Engine::GraphMode();
		return enabled;
	}

	bool MapEnabled()
	{
		static const bool enabled = ::RenderGraph::Engine::GraphMode();
		return enabled;
	}

	bool WorldMembranesEnabled()
	{
		if (!::RenderGraph::Engine::GraphMode() || g_worldMembranes == 0)
			return false;
		if (g_worldMembranes == 1 && ::RenderGraph::Engine::Native::Active()) {
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] world membranes: CS_DCLF_WORLD_MEMBRANES=1 draws them in guest only; native needs the game-half capture (CS_DCLF_WORLD_MEMBRANES=live reads live, for tests)");
			return false;
		}
		return true;
	}

	void DrawWorldMembranes()
	{
		Scenes::Native::RenderWorldMembranes();
	}

	Api::Feature Feature()
	{
		return { .name = "menu views", .install = &Install, .preflight = &Preflight, .status = &Status };
	}
}
