#include "Features/CameraLatencyFix/InputTap.h"

#include "EnginePorts/CodeCheck.h"
#include "Features/CameraLatencyFix.h"
#include "Globals.h"
#include "Input/CursorGate.h"
#include "Input/InputThread.h"
#include "Input/Seqlock.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"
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

		// What the game's polls took. Written only at the game's poll, of which one runs at a time (the job's or the early poll).
		struct GameSide
		{
			std::int64_t givenX = 0, givenY = 0, givenZ = 0;  // the input thread's totals at the game's last read
			double virtualX = 0.0, virtualY = 0.0;            // counts from no device, consumed when applied
			std::int64_t lastX = 0, lastY = 0;                // what the game's last read gave
			std::int64_t droppedX = 0, droppedY = 0;          // counts the game read but did not apply to look
			double padGainX = 0.0, padGainY = 0.0;            // counts a stick-second, from the last poll
			double padIntegralX = 0.0, padIntegralY = 0.0;    // the stick's integral at the last poll
			bool padValid = false;
			std::uint64_t version = 0;  // raised by each Publish
		};

		struct Tap
		{
			GameSide writer;  // the poll's copy
			Input::Seqlock<GameSide> published;

			void Publish()
			{
				++writer.version;
				published.Store(writer);
			}
		};

		Tap& Get()
		{
			static Tap tap;
			return tap;
		}

		std::int32_t Narrow(std::int64_t a_value)
		{
			return static_cast<std::int32_t>(std::clamp<std::int64_t>(a_value, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
		}

		/** @brief Whether the cursor may be confined to the window (not with bBackgroundMouse), and the mouse source. Game poll. */
		void PublishGameState()
		{
			static RE::Setting* backgroundMouse = [] {
				auto* ini = RE::INISettingCollection::GetSingleton();
				return ini ? ini->GetSetting("bBackgroundMouse:Controls") : nullptr;
			}();
			Input::CursorGate::AllowClip(!CS_ENGINE_READ(Ini, backgroundMouse && backgroundMouse->GetBool()));
			Input::Thread::SetRawInput(globals::features::cameraLatencyFix.settings.RawInput.Adopted());
		}

		// BSWin32MouseDevice::Poll's call of BSDirectInputManager::GetDeviceState(manager, device, 0x14, &dInputNextState), the engine's only
		// caller of the mouse's Acquire.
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
				game.lastX = sample.x - game.givenX;
				game.lastY = sample.y - game.givenY;
				MouseState out{ .x = Narrow(game.lastX), .y = Narrow(game.lastY), .z = Narrow(sample.wheel - game.givenZ) };
				if (sample.foreground)
					for (std::size_t i = 0; i < 5; ++i)
						out.buttons[i] = (sample.buttons >> i) & 1 ? 0x80 : 0;
				game.givenX = sample.x;
				game.givenY = sample.y;
				game.givenZ = sample.wheel;
				tap.Publish();
				std::memcpy(a_state, &out, sizeof(out));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// GOG's poll has no Steam overlay check before the read, so its site is where SE's is.
		std::uintptr_t MouseReadSite()
		{
			return REL::RelocationID(67491, 68802).address() + (Util::Runtime::IsGog() ? 0x5F : REL::Relocate(0x5F, 0x74));
		}
	}

	bool SiteIsEngines()
	{
		return RenderGraph::Engine::CodeCheck::IsEngineBranch("CameraLatencyFix", "the mouse poll's device read", MouseReadSite(), 0xE8);
	}

	void Install()
	{
		Input::Thread::Start();
		stl::write_thunk_call<MouseRead>(MouseReadSite());
		logger::info("[CameraLatencyFix] input tap: the mouse poll's device read is served by the input thread");
	}

	std::vector<LookHooks::OwnHook> OwnHooks()
	{
		const auto site = MouseReadSite();
		return { { "BSWin32MouseDevice::Poll's device read (call)", site, false, MouseRead::func.address() } };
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
		tap.Publish();
	}

	TapCounts Read()
	{
		// Both from between the same two polls. A poll in between may have dropped counts that an older sample does not hold.
		const auto& published = Get().published;
		auto game = published.Load();
		auto sample = Input::Thread::Read();
		for (auto now = published.Load(); now.version != game.version; now = published.Load()) {
			game = now;
			sample = Input::Thread::Read();
		}
		TapCounts counts{ static_cast<double>(sample.x - game.droppedX) + game.virtualX, static_cast<double>(sample.y - game.droppedY) + game.virtualY };
		// The integral stays when the gamepad disconnects, so the turn shown until then stays too.
		if (game.padValid) {
			double x, y;
			Input::Thread::StickIntegralAt(sample, Util::ClockTicks(), x, y);
			counts.x += game.padGainX * (x - game.padIntegralX);
			counts.y += game.padGainY * (y - game.padIntegralY);
		}
		return counts;
	}

	void ConsumePad(TapCounts a_counts, double a_seconds)
	{
		auto& tap = Get();
		auto& game = tap.writer;
		const auto sample = Input::Thread::Read();
		double x, y;
		Input::Thread::StickIntegralAt(sample, Util::ClockTicks(), x, y);
		// Also at the poll that finds the gamepad disconnected, for the turn since the one before.
		const bool valid = game.padValid;
		// The render side already turned by the last gain times the stick's integral, so that is consumed. The game's own turn would step the
		// drawn camera back when the stick is released or reversed. A push's first poll has no gain yet and takes the game's turn.
		const auto consume = [valid](double a_gain, double a_integral, double a_game) { return valid && a_gain != 0.0 ? a_gain * a_integral : a_game; };
		game.virtualX += consume(game.padGainX, x - game.padIntegralX, a_counts.x);
		game.virtualY += consume(game.padGainY, y - game.padIntegralY, a_counts.y);
		// The turn rate over the stick's position, not over its integral: a stick that just left the centre has almost no integral yet.
		// Too near the centre the stick has moved on since the game read it, so there is no gain until the next poll.
		const auto gain = [&](double a_turn, double a_stick) {
			constexpr double kMinStick = 0.1;
			return sample.padConnected && a_turn != 0.0 && std::abs(a_stick) > kMinStick ? a_turn / (std::max(a_seconds, 1e-4) * a_stick) : 0.0;
		};
		game.padGainX = gain(a_counts.x, sample.stickX);
		game.padGainY = gain(a_counts.y, sample.stickY);
		game.padIntegralX = x;
		game.padIntegralY = y;
		game.padValid = sample.padConnected;
		tap.Publish();
	}
}
