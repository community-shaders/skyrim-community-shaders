// MenuViews: the detours that put CS's menu scenes in place of the engine's renders.

#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/PluginMapScenes.h"

#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Settings/Switches.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/CodeAddress.h"
#include "Utils/Switches.h"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>

namespace DCLF::Features::MenuViews
{
	namespace
	{
		/**
		 * @brief The plugin whose call of an engine function led to the calling detour, or null when the game's own code did: the code
		 * that called into the game's innermost frames.
		 */
		const void* PluginBehindEngineCall()
		{
			std::array<void*, 32> frames{};
			const std::span stack(frames.data(), ::RtlCaptureStackBackTrace(0, static_cast<DWORD>(frames.size()), frames.data(), nullptr));
			const auto engine = std::ranges::find_if_not(stack, [](const void* a_frame) { return Util::CodeAddress::IsOwnCode(a_frame); });
			const auto caller = std::find_if_not(engine, stack.end(), [](const void* a_frame) { return Util::CodeAddress::IsGameCode(a_frame); });
			return caller == stack.end() || Util::CodeAddress::IsOwnCode(*caller) ? nullptr : *caller;
		}

		/**
		 * @brief UI3DSceneManager::Render (SE 51855, AE 52727). CS draws it; the engine's function is not entered. The menus' calls come
		 * from the UI stage, on the thread that renders. A plugin's call from the game thread (Inventory3DManager::Render for an item
		 * preview of its own) has no place in the frame, which another thread may be drawing, so it draws nothing.
		 */
		struct Menu3DRender
		{
			static DWORD thunk(RE::UI3DSceneManager* a_manager, int a_scheme, RE::NiCamera* a_camera, bool a_arg4)
			{
				if (!RenderGraph::Engine::Scaleform::BeginMenuScene())
					return 0;
				if (!::FrameAnchors::IsRenderOwner()) {
					static std::atomic_flag s_logged;
					if (const void* const plugin = PluginBehindEngineCall())
						RenderGraph::Engine::Tripwire::PluginGaps::Note(plugin, "UI3DSceneManager", "Render", "off the render thread, so the 3D scene is not drawn");
					else if (!s_logged.test_and_set())
						logger::warn("[DCLF] menu scenes: a menu's 3D scene was asked for off the render thread; it is not drawn");
					return 0;
				}
				return a_manager ? Scenes::Native::Render(a_manager, a_scheme, a_camera, a_arg4) : 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief LocalMapRenderer::Render (SE 16094, AE 16335): the local map's land, objects and fog of war. CS draws it from the scene
		 * (Scenes::Native::RenderLocalMap), and the engine's function is not entered. The map menu's call comes from the UI stage, which
		 * draws the map at once. Another plugin calls it for a minimap of its own, most from the game thread in a menu's PreDisplay.
		 * Such a call copies the scene now, and the render thread draws the copy (RequestLocalMap). A plugin that submits the scene by itself does not come here (PluginMapScenes.h).
		 */
		struct LocalMapRender
		{
			static void thunk(void* a_renderer)
			{
				const void* const caller = _ReturnAddress();
				// The render owner's call in DrawInterface runs while the game thread waits, so it may read the scene too.
				const bool owner = ::FrameAnchors::IsRenderOwner();
				if ((owner || ::FrameAnchors::IsMainThread()) && !(owner && RenderGraph::Engine::Scaleform::InMapPreDisplay())) {
					Scenes::Native::RequestLocalMap(a_renderer);
					return;
				}
				if (!owner) {
					RenderGraph::Engine::Tripwire::PluginGaps::Note(caller, "LocalMapRenderer", "Render",
						"on a thread that may not read the scene, so no map is drawn");
					// A plugin may also reach it through an engine function, and then the caller is the game's code.
					static std::atomic_flag s_logged;
					if (Util::CodeAddress::IsGameCode(caller) && !s_logged.test_and_set())
						logger::warn("[DCLF] local map: the game's own code asked for it on a thread that cannot draw it ({}); nothing is drawn",
							Util::CodeAddress::Describe(caller));
					return;
				}
				RenderGraph::Engine::Scaleform::NoteOtherUiWork("the local map's render");
				Scenes::Native::RenderLocalMap(a_renderer);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void InstallSceneHooks()
		{
			PluginMapScenes::Install();
			stl::detour_thunk<Menu3DRender>(REL::RelocationID(51855, 52727));
			stl::detour_thunk<LocalMapRender>(REL::RelocationID(16094, 16335));
			if (!Menu3DRender::func.address() || !LocalMapRender::func.address())
				::RenderGraph::Fatal("menu views", fmt::format("a menu scene detour did not attach (menu 3D {}, local map {}), and nothing else draws that scene",
													   Menu3DRender::func.address() != 0, LocalMapRender::func.address() != 0));
		}

		// first-person.membranes: the shells on the arms and what they hold, in first person's colour epoch.
		constexpr Api::PassDef kFirstPersonMembranes{ .key = "first-person.membranes", .passName = "{view}.membranes", .kind = Api::PassKind::Render, .make = &Scenes::SceneDraws::MakeFirstPersonPass, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true };

		void Install(Api::InstallContext& a_context)
		{
			// The frame may render on CS's render thread, so the game half copies the scene graph and the effect data into the frame
			// ticket (TicketPart::Membranes).
			Scenes::Native::RegisterMembranesCapture();
			Scenes::Native::RegisterLocalMapRequests();
			a_context.RegisterPass(kFirstPersonMembranes);
			a_context.RegisterViewWork({ .view = FirstPerson::gView, .point = Api::ViewPoint::EpochBefore, .run = &Scenes::Native::RenderFirstPersonMembranes });
			a_context.RegisterViewWork({ .view = FirstPerson::gView, .point = Api::ViewPoint::EpochCommit, .run = &Scenes::SceneDraws::CommitFirstPerson });
			InstallSceneHooks();
			Family::AddSetup("menu scenes", &Scenes::SceneDraws::Setup);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "menu views", .install = &Install };
	}
}
