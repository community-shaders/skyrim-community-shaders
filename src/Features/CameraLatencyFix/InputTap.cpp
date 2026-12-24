#include "Features/CameraLatencyFix/InputTap.h"

#include "Features/CameraLatencyFix.h"
#include "Globals.h"
#include "Input/InputThread.h"
#include "Input/Seqlock.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Runtime.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace CameraLatency::InputTap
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

		// What the game's polls took. Written only at the game's poll (one poll at a time: the serving thread's job or the early poll).
		struct GameSide
		{
			std::int64_t givenX = 0, givenY = 0, givenZ = 0;  // the input thread's totals at the game's last read
			double virtualX = 0.0, virtualY = 0.0;            // counts from no device, consumed when applied
			std::int64_t lastX = 0, lastY = 0;                // what the game's last read gave
			std::int64_t droppedX = 0, droppedY = 0;          // counts the game read but did not apply to look
			double padGainX = 0.0, padGainY = 0.0;            // counts a stick-second, from the last poll
			double padIntegralX = 0.0, padIntegralY = 0.0;    // the stick's integral at the last poll
			bool padValid = false;
		};

		struct Tap
		{
			GameSide writer;  // the poll's copy
			Input::Seqlock<GameSide> published;
			std::atomic<std::uint64_t> gameReads{ 0 }, renderReads{ 0 }, padPolls{ 0 };
			std::atomic<bool> installed{ false };
		};

		Tap& Get()
		{
			static Tap tap;
			return tap;
		}

		std::int64_t Now()
		{
			LARGE_INTEGER counter;
			QueryPerformanceCounter(&counter);
			return counter.QuadPart;
		}

		std::int32_t Narrow(std::int64_t a_value)
		{
			return static_cast<std::int32_t>(std::clamp<std::int64_t>(a_value, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
		}

		/**
		* @brief The game's window, whether the input thread may confine the cursor (not while paused or with bBackgroundMouse), and the
		* mouse source setting as adopted. Game poll.
		*/
		void PublishGameState()
		{
			static RE::Setting* backgroundMouse = [] {
				auto* ini = RE::INISettingCollection::GetSingleton();
				return ini ? ini->GetSetting("bBackgroundMouse:Controls") : nullptr;
			}();
			static void* window = nullptr;
			if (!window)
				if (auto* renderer = CS_ENGINE_READ(Renderer, Other, RE::BSGraphics::Renderer::GetSingleton()))
					window = reinterpret_cast<void*>(renderer->GetRuntimeData().renderWindows[0].hWnd);
			const auto* main = RE::Main::GetSingleton();
			const auto* ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton());
			const bool paused = !ui || ui->numPausesGame != 0 || (main && main->GetRuntimeData().freezeTime);
			const bool background = CS_ENGINE_READ(Ini, Other, backgroundMouse && backgroundMouse->GetBool());
			Input::Thread::SetGameState(window, !paused && !background);
			Input::Thread::SetRawInput(globals::features::cameraLatencyFix.settings.RawInput.Adopted());
		}

		// BSWin32MouseDevice::Poll's call of BSDirectInputManager::GetDeviceState(manager, device, 0x14, &dInputNextState). That wrapper
		// is the engine's only caller of the mouse's Acquire, so with this thunk the game never acquires the mouse.
		struct MouseRead
		{
			static void thunk(void* a_manager, void* a_device, std::uint32_t a_size, void* a_state)
			{
				auto& tap = Get();
				if (!a_device || a_size != sizeof(MouseState) || !Input::Thread::Running()) {
					tap.writer.lastX = tap.writer.lastY = 0;
					func(a_manager, a_device, a_size, a_state);
					return;
				}
				Input::Thread::ServeMouseDevice(a_device);
				PublishGameState();
				const auto sample = Input::Thread::Read();
				auto& game = tap.writer;
				// The game gets every count since it last read, and the newest buttons while it has the foreground.
				MouseState out;
				out.x = Narrow(sample.x - game.givenX);
				out.y = Narrow(sample.y - game.givenY);
				out.z = Narrow(sample.wheel - game.givenZ);
				if (sample.foreground)
					for (std::size_t i = 0; i < 5; ++i)
						out.buttons[i] = (sample.buttons >> i) & 1 ? 0x80 : 0;
				game.lastX = sample.x - game.givenX;
				game.lastY = sample.y - game.givenY;
				game.givenX = sample.x;
				game.givenY = sample.y;
				game.givenZ = sample.wheel;
				tap.published.Store(game);
				tap.gameReads.fetch_add(1, std::memory_order_relaxed);
				std::memcpy(a_state, &out, sizeof(out));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		/** @brief BSWin32MouseDevice::Poll's device read. GOG's poll has no Steam overlay check before it, so it sits where SE's does. */
		std::uintptr_t MouseReadSite()
		{
			return REL::RelocationID(67491, 68802).address() + (Util::Runtime::IsGog() ? 0x5F : REL::Relocate(0x5F, 0x74));
		}
	}

	void Install()
	{
		Input::Thread::Start();
		const auto site = MouseReadSite();
		if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
			SKSE::stl::report_and_fail("Camera Latency Fix: the mouse poll's device read is not the engine's call (another mod patched it)");
		stl::write_thunk_call<MouseRead>(site);
		Get().installed.store(true, std::memory_order_release);
		logger::info("[CameraLatencyFix] input tap: the mouse poll's device read is served by the input thread");
	}

	bool Installed()
	{
		return Get().installed.load(std::memory_order_acquire);
	}

	std::vector<LookHooks::OwnHook> OwnHooks()
	{
		if (!Installed())
			return {};
		const auto site = MouseReadSite();
		return { { "BSWin32MouseDevice::Poll's device read (call)", site, false, MouseRead::func.address(), 0 } };
	}

	TapCounts Consumed()
	{
		const auto game = Get().published.Load();
		return { static_cast<double>(game.givenX - game.droppedX) + game.virtualX, static_cast<double>(game.givenY - game.droppedY) + game.virtualY };
	}

	bool LastReadMoved()
	{
		const auto& game = Get().writer;
		return game.lastX != 0 || game.lastY != 0;
	}

	void DropLastRead()
	{
		auto& tap = Get();
		auto& game = tap.writer;
		if (game.lastX == 0 && game.lastY == 0)
			return;
		game.droppedX += std::exchange(game.lastX, 0);
		game.droppedY += std::exchange(game.lastY, 0);
		tap.published.Store(game);
	}

	TapCounts Read()
	{
		auto& tap = Get();
		const auto sample = Input::Thread::Read();
		const auto game = tap.published.Load();
		tap.renderReads.fetch_add(1, std::memory_order_relaxed);
		TapCounts counts{ static_cast<double>(sample.x - game.droppedX) + game.virtualX, static_cast<double>(sample.y - game.droppedY) + game.virtualY };
		// The gamepad between polls: the game's gain at its last poll times the stick's integral since then.
		if (game.padValid && sample.padConnected) {
			double x, y;
			Input::Thread::StickIntegralAt(sample, Now(), x, y);
			counts.x += game.padGainX * (x - game.padIntegralX);
			counts.y += game.padGainY * (y - game.padIntegralY);
		}
		return counts;
	}

	void ConsumeVirtual(TapCounts a_counts)
	{
		auto& tap = Get();
		tap.writer.virtualX += a_counts.x;
		tap.writer.virtualY += a_counts.y;
		tap.published.Store(tap.writer);
	}

	void ConsumePad(TapCounts a_counts, double a_seconds)
	{
		auto& tap = Get();
		auto& game = tap.writer;
		const auto sample = Input::Thread::Read();
		double x = 0.0, y = 0.0;
		if (sample.padConnected)
			Input::Thread::StickIntegralAt(sample, Now(), x, y);
		const bool valid = sample.padConnected && game.padValid;
		// The render side already turned by the last gain times the stick's integral since the last poll, so exactly that is consumed:
		// taking the game's own turn instead would step the drawn camera back when the stick is released or reversed. The first poll
		// of a push has no gain yet and takes the game's turn.
		const auto consume = [valid](double a_gain, double a_integral, double a_game) { return valid && a_gain != 0.0 ? a_gain * a_integral : a_game; };
		game.virtualX += consume(game.padGainX, x - game.padIntegralX, a_counts.x);
		game.virtualY += consume(game.padGainY, y - game.padIntegralY, a_counts.y);
		// The gain is the poll's turn rate over the stick's position now, not over its integral since the last poll: a stick that just
		// left the centre has almost no integral yet. Too near the centre, the stick has moved on since the game
		// read it, and there is no gain until the next poll.
		const auto gain = [&](double a_turn, double a_stick) {
			constexpr double kMinStick = 0.1;
			return sample.padConnected && a_turn != 0.0 && std::abs(a_stick) > kMinStick ? a_turn / (std::max(a_seconds, 1e-4) * a_stick) : 0.0;
		};
		game.padGainX = gain(a_counts.x, sample.stickX);
		game.padGainY = gain(a_counts.y, sample.stickY);
		game.padIntegralX = x;
		game.padIntegralY = y;
		game.padValid = sample.padConnected;
		tap.published.Store(game);
		if (game.padGainX != 0.0 || game.padGainY != 0.0)
			tap.padPolls.fetch_add(1, std::memory_order_relaxed);
	}

	TapStats GetStats()
	{
		const auto& tap = Get();
		return { tap.gameReads.load(std::memory_order_relaxed), tap.renderReads.load(std::memory_order_relaxed), tap.padPolls.load(std::memory_order_relaxed) };
	}
}
