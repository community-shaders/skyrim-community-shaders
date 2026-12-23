// MenuViews: the detours that put CS's menu scenes in place of the engine's renders (graph mode).

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/Tripwire.h"

#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Settings/Switches.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Utils/NativeHooks.h"
#include "Utils/Switches.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <intrin.h>

#include <atomic>
#include <string>

namespace DCLF::Features::MenuViews
{
	namespace
	{
		/**
		 * @brief UI3DSceneManager::Render (SE 51855, AE 52727). CS draws it; the engine's function is not entered.
		 */
		struct Menu3DRender
		{
			static DWORD thunk(RE::UI3DSceneManager* a_manager, int a_scheme, RE::NiCamera* a_camera, bool a_arg4)
			{
				NativeHooks::Fired<Menu3DRender>();
				RenderGraph::Engine::Scaleform::NoteOtherUiWork("a menu scene");
				return a_manager ? Scenes::Native::Render(a_manager, a_scheme, a_camera, a_arg4) : 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief LocalMapRenderer::Render (SE 16094, AE 16335): the local map's land, objects and fog of war. CS draws it from the scene
		 * (Scenes::Native::RenderLocalMap), and the engine's function is not entered. Another plugin calls it from the game thread for a
		 * minimap of its own. Only the render owner can draw it, so that call draws nothing.
		 */
		struct LocalMapRender
		{
			static void thunk(void* a_renderer)
			{
				const void* const caller = _ReturnAddress();
				NativeHooks::Fired<LocalMapRender>();
				if (!::FrameAnchors::IsRenderOwner()) {
					RenderGraph::Engine::Tripwire::PluginGaps::Note(caller, "LocalMapRenderer", "Render", "off the thread that draws the frame, so no map is drawn");
					// A plugin may also reach it through an engine function, and then the caller is the game's code.
					static std::atomic_flag s_logged;
					if (RenderGraph::Engine::Tripwire::IsGameCode(caller) && !s_logged.test_and_set())
						logger::warn("[DCLF] local map: the game's own code asked for it off the thread that draws the frame ({}); nothing is drawn",
							RenderGraph::Engine::Tripwire::DescribeCaller(caller));
					return;
				}
				RenderGraph::Engine::Scaleform::NoteOtherUiWork("the local map's render");
				Scenes::Native::RenderLocalMap(a_renderer);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void InstallSceneHooks()
		{
			stl::detour_thunk<Menu3DRender>(REL::RelocationID(51855, 52727));
			stl::detour_thunk<LocalMapRender>(REL::RelocationID(16094, 16335));
			NativeHooks::Reached<Menu3DRender>("a menu that shows a 3D object");
			NativeHooks::Reached<LocalMapRender>("the local map");
			if (!Menu3DRender::func.address() || !LocalMapRender::func.address())
				::RenderGraph::Fatal("menu views", fmt::format("a menu scene detour did not attach (menu 3D {}, local map {}), and nothing else draws that scene",
													   Menu3DRender::func.address() != 0, LocalMapRender::func.address() != 0));
		}

		// first-person.membranes: the shells on the arms and what they hold, in first person's colour epoch.
		constexpr Api::PassDef kFirstPersonMembranes{ .key = "first-person.membranes", .passName = "{view}.membranes", .kind = Api::PassKind::Render,
			.make = &Scenes::SceneDraws::MakeFirstPersonPass, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true };

		void Install(Api::InstallContext& a_context)
		{
			// The frame may render on CS's render thread, so the game half copies the scene graph and the effect data into the frame
			// ticket (TicketPart::Membranes).
			Scenes::Native::RegisterMembranesCapture();
			a_context.RegisterPass(kFirstPersonMembranes);
			a_context.RegisterViewWork({ .view = FirstPerson::gView, .point = Api::ViewPoint::EpochBefore, .run = &Scenes::Native::RenderFirstPersonMembranes });
			a_context.RegisterViewWork({ .view = FirstPerson::gView, .point = Api::ViewPoint::EpochCommit, .run = &Scenes::SceneDraws::CommitFirstPerson });
			InstallSceneHooks();
			Family::AddSetup("menu scenes", &Scenes::SceneDraws::Setup);
		}
	}

	namespace
	{
		std::string Status()
		{
			return std::string("menu scenes: ") + Scenes::SceneDraws::Status();
		}
	}

	void DrawWorldMembranes()
	{
		Scenes::Native::RenderWorldMembranes();
	}

	Api::Feature Feature()
	{
		return { .name = "menu views", .install = &Install, .status = &Status };
	}
}
