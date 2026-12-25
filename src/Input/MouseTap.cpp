#include "PCH.h"

#include "Input/MouseTap.h"

#include "Globals.h"
#include "Input/InputThread.h"
#include "Menu.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace Input::MouseTap
{
	namespace
	{
		// DIMOUSESTATE2, the state BSWin32MouseDevice::Poll asks for (size 0x14).
		struct MouseState
		{
			std::int32_t x = 0, y = 0, z = 0;
			std::array<std::uint8_t, 8> buttons{};
		};
		static_assert(sizeof(MouseState) == 0x14);

		std::int32_t Narrow(std::int64_t a_value)
		{
			return static_cast<std::int32_t>(std::clamp<std::int64_t>(a_value, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
		}

		/**
		 * @brief The game's window, whether the input thread may confine the cursor (not while paused or with bBackgroundMouse), and the
		 * mouse source setting. Game poll.
		 */
		void PublishGameState()
		{
			static RE::Setting* backgroundMouse = [] {
				auto* ini = RE::INISettingCollection::GetSingleton();
				return ini ? ini->GetSetting("bBackgroundMouse:Controls") : nullptr;
			}();
			static void* window = nullptr;
			if (!window)
				if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
					window = reinterpret_cast<void*>(renderer->GetRuntimeData().renderWindows[0].hWnd);
			const auto* main = RE::Main::GetSingleton();
			const auto* ui = RE::UI::GetSingleton();
			const bool paused = !ui || ui->numPausesGame != 0 || (main && main->GetRuntimeData().freezeTime);
			const bool background = backgroundMouse && backgroundMouse->GetBool();
			Input::Thread::SetGameState(window, !paused && !background);
			Input::Thread::SetRawInput(globals::menu->GetSettings().UseHardwareCursor);
		}

		// BSWin32MouseDevice::Poll's call of BSDirectInputManager::GetDeviceState(manager, device, 0x14, &dInputNextState). That wrapper
		// is the engine's only caller of the mouse's Acquire, so with this thunk the game never acquires the mouse.
		struct MouseRead
		{
			static void thunk(void* a_manager, void* a_device, std::uint32_t a_size, void* a_state)
			{
				if (!a_device || a_size != sizeof(MouseState) || !Input::Thread::Running()) {
					func(a_manager, a_device, a_size, a_state);
					return;
				}
				Input::Thread::ServeMouseDevice(a_device);
				PublishGameState();
				const auto sample = Input::Thread::Read();
				// The game gets every count since it last read, and the newest buttons while it has the foreground.
				static std::int64_t givenX = 0, givenY = 0, givenWheel = 0;
				MouseState out;
				out.x = Narrow(sample.x - givenX);
				out.y = Narrow(sample.y - givenY);
				out.z = Narrow(sample.wheel - givenWheel);
				if (sample.foreground)
					for (std::size_t i = 0; i < 5; ++i)
						out.buttons[i] = (sample.buttons >> i) & 1 ? 0x80 : 0;
				givenX = sample.x;
				givenY = sample.y;
				givenWheel = sample.wheel;
				std::memcpy(a_state, &out, sizeof(out));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSWin32MouseDevice::Poll's device read. GOG's 1.6.1179 poll has no Steam overlay check before it, so it sits where SE's does. */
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
			logger::warn("[Input] the mouse poll's device read is not the engine's call; the game keeps its own mouse read and the menu draws its cursor");
			return;
		}
		Input::Thread::Start();
		stl::write_thunk_call<MouseRead>(site);
		logger::info("[Input] the mouse poll's device read is served by the input thread");
	}
}
