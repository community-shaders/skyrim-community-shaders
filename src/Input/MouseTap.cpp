#include "PCH.h"

#include "Input/MouseTap.h"

#include "Globals.h"
#include "Input/InputThread.h"
#include "Menu.h"

#ifndef DIRECTINPUT_VERSION
#	define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>

namespace Input::MouseTap
{
	namespace
	{
		/** @brief Tells the input thread the game's window, whether it may confine the cursor (not while paused or with bBackgroundMouse), and the source setting. */
		void PublishGameState()
		{
			static RE::Setting* backgroundMouse = [] {
				auto* ini = RE::INISettingCollection::GetSingleton();
				return ini ? ini->GetSetting("bBackgroundMouse:Controls") : nullptr;
			}();
			static HWND window = nullptr;
			if (!window)
				if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
					window = reinterpret_cast<HWND>(renderer->GetRuntimeData().renderWindows[0].hWnd);
			const auto* main = RE::Main::GetSingleton();
			const auto* ui = RE::UI::GetSingleton();
			const bool paused = !ui || ui->numPausesGame != 0 || (main && main->GetRuntimeData().freezeTime);
			const bool background = backgroundMouse && backgroundMouse->GetBool();
			Thread::SetGameState(window, !paused && !background);
			Thread::SetRawInput(globals::menu->GetSettings().UseHardwareCursor);
		}

		/**
		 * @brief BSWin32MouseDevice::Poll's call of BSDirectInputManager::GetDeviceState(manager, device, size, &dInputNextState).
		 *
		 * That wrapper is the engine's only caller of the mouse's Acquire, so with this thunk the game never acquires the mouse.
		 */
		struct MouseRead
		{
			static void thunk(void* a_manager, IDirectInputDevice8A* a_device, std::uint32_t a_size, void* a_state)
			{
				if (!a_device || a_size != sizeof(DIMOUSESTATE2) || !Thread::Running()) {
					func(a_manager, a_device, a_size, a_state);
					return;
				}
				Thread::ServeMouseDevice(a_device);
				PublishGameState();

				// The game gets every count since it last read, and the newest buttons while it has the foreground.
				static Thread::Sample given;
				const auto sample = Thread::Read();
				DIMOUSESTATE2 state{};
				state.lX = static_cast<LONG>(sample.x - given.x);
				state.lY = static_cast<LONG>(sample.y - given.y);
				state.lZ = static_cast<LONG>(sample.wheel - given.wheel);
				if (sample.foreground)
					for (std::size_t i = 0; i < Thread::kButtonCount; ++i)
						state.rgbButtons[i] = (sample.buttons >> i) & 1 ? 0x80 : 0;
				given = sample;
				*static_cast<DIMOUSESTATE2*>(a_state) = state;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The address of the call MouseRead replaces. GOG's 1.6.1179 has no Steam overlay check before it, so it sits where SE's does. */
		std::uintptr_t MouseReadSite()
		{
			const bool gog = REL::Module::get().version() == REL::Version(1, 6, 1179, 0);
			return REL::RelocationID(67491, 68802).address() + (gog ? 0x5F : REL::Relocate(0x5F, 0x74));
		}
	}

	void Install()
	{
		const auto site = MouseReadSite();
		const auto getDeviceState = REL::RelocationID(67375, 68677).address();
		const bool isCall = *reinterpret_cast<const std::uint8_t*>(site) == 0xE8;
		if (!isCall || site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1) != getDeviceState) {
			logger::warn("[Input] another mod replaced the mouse poll's device read, so the game keeps its own; the menu draws its cursor while Windows hides it");
			return;
		}
		if (!Thread::Start())
			return;
		stl::write_thunk_call<MouseRead>(site);
		logger::info("[Input] the mouse poll's device read is served by the input thread");
	}
}
