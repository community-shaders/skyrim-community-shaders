// The vanilla screenshot: the capture takes PrintScreen's request before Main::DrawFrame sees it and runs the engine's function (SE 35882 / AE
// 36853), which names the file, shows the message, moves iScreenShotIndex and saves the INI. Its Renderer::SaveRenderTargetToFile call asks CS's
// Screenshot feature for the frame of the update being captured, or of the next one. The capture mode (AE
// 36591) and Papyrus's TakeScreenshot call the same function.
// A save's screenshot: the manager's +0x211 asks for it. The render side copies the frame into kSAVE_GAME_SCREENSHOT (SaveShot). Once that is
// submitted, a later capture completes the request as the engine did (+0x211 cleared, +0x218 the frame counter), and the save is written.

#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/CodeAddress.h"
#include "Utils/FileSystem.h"
#include "Utils/VersionedRelocation.h"

#include <DirectXTex.h>
#include <ORGModuleServices/Async/LatestSlot.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativePost
	{
		namespace
		{
			/** @brief A file name, or null for the next numbered one, and the format. */
			using SaveScreenshot = void (*)(const char*, std::int32_t);
			constexpr std::int32_t kPng = 3;

			/**
			* @brief What Main::DrawFrame's call of the screenshot function leads to when a plugin hooked it, as Photo Mode does to take its own
			* picture and show the menus again. Such a hook goes on to the engine's function when it takes none. Null without a hook. DrawFrame
			* itself never gets there.
			*/
			SaveScreenshot PluginsOnDrawFrame()
			{
				static const SaveScreenshot plugins = []() -> SaveScreenshot {
					const auto target = Util::VersionedRelocation::GetCallTarget(REL::RelocationID(35556, 36555).address() + REL::Relocate(0x48E, 0x454));
					if (!target || target == REL::RelocationID(35882, 36853).address())
						return nullptr;
					logger::info("[ORG] ImageSpace: {} hooks the game's screenshot; it runs once the picture it may read is ready", Util::CodeAddress::Describe(Util::CodeAddress::PastStubs(reinterpret_cast<const void*>(target))));
					return reinterpret_cast<SaveScreenshot>(target);
				}();
				return plugins;
			}

			/**
			* @brief The call in the screenshot function (SE 35882 +0x73, AE 36853 +0x69). The engine names the file relative to the game's folder.
			*/
			struct SaveScreenshotTarget
			{
				static void thunk(void*, std::uint32_t, const char* a_file, std::int32_t)
				{
					const char* name = a_file ? a_file : "ScreenShot.png";
					std::error_code error;
					auto path = std::filesystem::absolute(name, error);
					if (error)
						path = name;
					// The capture calls in before its snapshot counts, and Papyrus from its own threads.
					const auto snapshot = Snapshot::LastGameId() + 1;
					logger::info("[ORG] ImageSpace: vanilla screenshot to {} (snapshot {})", Util::PathHelpers::ToUtf8(path), snapshot);
					globals::features::screenshotFeature.RequestCapture(std::move(path), snapshot);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief The pixels for the plugins' hooks, null when they could not be had. */
			struct PluginPicture
			{
				std::shared_ptr<const DirectX::ScratchImage> pixels;
			};
			org::async::LatestSlot<PluginPicture> g_pluginPicture;

			/**
			* @brief One request of the game's for a_plugins, over several updates. A plugin copies the screen and maps the copy at once, and the game thread can't
			* wait for the render thread. So the picture is taken first, of a frame with the interface as it is now, and the plugins run when it is there.
			* The menus that Photo Mode hid stay hidden until then. That run also serves the requests made since, and ends them for the plugin.
			*/
			void ServePlugins(SaveScreenshot a_plugins, bool& a_queued)
			{
				static bool s_asked = false;
				const bool queued = std::exchange(a_queued, false);
				if (const auto picture = g_pluginPicture.Take()) {
					s_asked = false;
					std::optional<Tripwire::ForeignDraws::PictureScope> scope;
					if (picture->pixels)
						scope.emplace(*picture->pixels->GetImage(0, 0, 0));
					a_plugins(nullptr, kPng);
					return;
				}
				if (s_asked || !queued)
					return;
				s_asked = true;
				const auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
				// Overlays that plugins draw after the menus are no part of the engine's picture: Photo Mode adds its own to the file itself.
				const bool withoutInterface = ui && !ui->IsShowingMenus();
				globals::features::screenshotFeature.RequestPicture(Snapshot::LastGameId() + 1, withoutInterface,
					[](std::shared_ptr<const DirectX::ScratchImage> a_pixels) { g_pluginPicture.Post(std::make_unique<PluginPicture>(std::move(a_pixels))); });
			}
		}

		void InstallScreenshots()
		{
			stl::write_thunk_call<SaveScreenshotTarget>(REL::RelocationID(35882, 36853).address() + REL::Relocate(0x73, 0x69));
			logger::info("[ORG] ImageSpace: the Screenshot feature saves the vanilla screenshot");
		}

		void CaptureScreenshots(Block& a_block)
		{
			if (auto* controls = RE::MenuControls::GetSingleton(); controls && controls->screenshotHandler) {
				auto& queued = controls->screenshotHandler->screenshotQueued;
				// As Main::DrawFrame calls it: PNG, named from iScreenShotIndex.
				if (const auto plugins = PluginsOnDrawFrame())
					ServePlugins(plugins, queued);
				else if (std::exchange(queued, false))
					reinterpret_cast<SaveScreenshot>(REL::RelocationID(35882, 36853).address())(nullptr, kPng);
			}

			static std::uint32_t s_saveShots = 0, s_inFlight = 0;
			const auto base = ManagerBase();
			if (!base)
				return;
			// The copy is submitted: complete the request as RenderEndOfFrameEffects did.
			if (s_inFlight && SaveShot().Completed() >= s_inFlight) {
				Field<bool>(base, 0x211) = false;
				Field<std::uint64_t>(base, 0x218) = (std::max)(std::uint64_t{ 1 }, static_cast<std::uint64_t>(*G().frameCounter));
				if (s_inFlight <= 16)
					logger::info("[ORG] post chain: save screenshot {} copied by the render side, completed for the game", s_inFlight);
				s_inFlight = 0;
			}
			// +0x211 stays set while the copy is pending, so the pump asks for nothing more.
			if (!s_inFlight && Field<bool>(base, 0x211))
				s_inFlight = ++s_saveShots;
			a_block.saveShots = s_saveShots;
		}
	}
}
