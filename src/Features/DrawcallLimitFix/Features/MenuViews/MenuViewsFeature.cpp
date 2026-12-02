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

		/** @brief CS_DCLF_WORLD_MEMBRANES as read at install: whether graph modes draw the world's membranes. */
		bool g_worldMembranes = true;

		void Install(Api::InstallContext& a_context)
		{
			// On by default. Guest renders on the game thread and reads the scene graph and the effect data at the render point. Native
			// renders on CS's render thread, so its game half copies them into the frame ticket (TicketPart::WorldMembranes).
			const auto worldMembranes = a_context.RegisterSwitch({ .name = "CS_DCLF_WORLD_MEMBRANES", .kind = Api::SwitchKind::Feature, .reduced = Api::SwitchReduced::Never,
				.description = "1 (default): CS draws the world's membranes (enchantment glows, hit shaders, Detect Life) in graph modes, after the "
							   "deferred composite; native from the game half's copy. 0: graph modes draw none",
				.after = "CS_DCLF_EFFECT_RIGID_SKINS" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_WORLD_MEMBRANES_DUMP", .kind = Api::SwitchKind::Diagnostic,
				.description = "N: the log gives every draw's latched constants and the frame rows of the first frame with N world membrane draws or more",
				.after = "CS_DCLF_WORLD_MEMBRANES" });
			g_worldMembranes = SwitchValue(worldMembranes) != "0";
			if (g_worldMembranes)
				Scenes::Native::RegisterWorldMembranesCapture();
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
		return g_worldMembranes && ::RenderGraph::Engine::GraphMode();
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
