// The command and wait registries, and the generic commands, which work with every feature off. A step names a command by "do" and
// passes "arg". Features register their own (DCLF's under "dclf:").
// Release builds (CS_RELEASE_PROFILE) run no test configuration: the registries take nothing and run nothing (the end of this file).
#include "Testing/Internal.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Features/CameraLatencyFix/LateLook.h"
#	include "Snapshot/EngineReads.h"
#	include "Snapshot/FrameCamera.h"
#	include "Testing/ForeignDepth.h"
#	include "Testing/Internal.h"

#	include "CSEditor/EditorWindow.h"
#	include "Features/CSEditor.h"
#	include "Feature.h"
#	include "Features/Effects11.h"
#	include "Features/Effects11/SettingManager.h"
#	include "Features/HDRDisplay.h"
#	include "Features/PostProcessing.h"
#	include "Features/ScreenshotFeature.h"
#	include "FlickerScope/FlickerScope.h"
#	include "Features/Upscaling.h"
#	include "Globals.h"
#	include "Input/InputThread.h"
#	include "Menu.h"
#	include "Profiler.h"
#	include "RenderGraph/Engine/Bink/Bink.h"
#	include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#	include "RenderGraph/Engine/Tripwire/ForeignDraws.h"
#	include "RenderGraph/Frame/Recipe.h"
#	include "SaveManager.h"
#	include "ShaderCache.h"
#	include "Simulation/Lane/Lane.h"
#	include "Simulation/Lane/Physics.h"
#	include "Snapshot/Publication.h"
#	include "StallProbe.h"
#	include "State.h"
#	include "Utils/Climate.h"
#	include "Utils/GameThread.h"
#	include "TextureStreaming/Streamer.h"
#	include "Vram/BlockTrim.h"
#	include "Vram/MemProbe.h"
#	include "Vram/SpillLab.h"
#	include "Vram/VramLedger.h"

#	include "Features/DrawcallLimitFix/Diagnostics/Capture/Capture.h"
#	include "Features/DrawcallLimitFix/Diagnostics/TelemetryProfile.h"

#	include <atomic>
#	include <bit>
#	include <charconv>
#	include <cmath>
#	include <set>
#	include <sstream>
#	include <thread>

namespace Testing
{
	namespace
	{
		using PrefixCommand = std::function<bool(const std::string&, const std::string&, std::string&)>;

		struct Registry
		{
			std::mutex mutex;
			std::map<std::string, Command, std::less<>> commands;
			std::vector<std::pair<std::string, PrefixCommand>> prefixes;
			std::map<std::string, std::function<bool()>, std::less<>> waits;
			std::map<std::string, Command, std::less<>> featureCommands;  // "<owner>.<name>", for the "call" step
			std::set<std::string, std::less<>> signals;                   // "signal" commands not yet taken by a wait
		};

		Registry& Commands()
		{
			static Registry registry;
			return registry;
		}

		// Frames left of a move or turn command, and its amount a frame. Render thread.
		struct Motion
		{
			std::uint32_t frames = 0;
			float amount = 0.0f;
		};
		Motion moving, turning;

		// The "look" command's mouse counts: a steady amount each input poll, and a one-poll step. Any thread.
		std::atomic<std::int32_t> g_lookSteady{ 0 }, g_lookSteadyY{ 0 };
		std::atomic<std::int32_t> g_lookStep{ 0 }, g_lookStepY{ 0 };
		std::atomic<std::int32_t> g_lookAngle{ 0 };

		/**
		 * @brief "look": <x>[,<y>] each input poll from now on (0 stops), or step:<x>[,<y>] in the next poll only. Mouse counts (x right,
		 * y down) added to the look vector the poll's events left (an unfocused game drops its mouse events), as the mouse would set it,
		 * so the next player update turns the player or the camera by its own rules. With Camera Latency Fix's late look they go
		 * through its input tap, so the render side sees them as the game does. Background-safe: no OS input.
		 * The stall probe logs each step's poll time (stall-looks.csv), so stall.py can time the step to the first Present that shows it.
		 * angle:<counts> adds the same counts' yaw (0.00025 radians a count) straight to the player's angle at the next
		 * PlayerCharacter::Update's start; it needs the stall probe's look hops.
		 */
		bool StartLook(const std::string& a_arg, std::string& a_error)
		{
			const bool step = a_arg.starts_with("step:");
			const bool angle = a_arg.starts_with("angle:");
			std::string digits = a_arg;
			if (step)
				digits = a_arg.substr(5);
			else if (angle)
				digits = a_arg.substr(6);
			std::int32_t x = 0, y = 0;
			const char* const digitsEnd = digits.data() + digits.size();
			auto result = std::from_chars(digits.data(), digitsEnd, x);
			if (result.ec == std::errc{} && result.ptr != digitsEnd && *result.ptr == ',' && !angle)
				result = std::from_chars(result.ptr + 1, digitsEnd, y);
			if (result.ec != std::errc{} || result.ptr != digitsEnd) {
				a_error = fmt::format("'{}' is not <x>[,<y>], step:<x>[,<y>] or angle:<counts>", a_arg);
				return false;
			}
			if (angle) {
				g_lookAngle.store(x, std::memory_order_release);
			} else if (step) {
				g_lookStepY.store(y, std::memory_order_release);
				g_lookStep.store(x, std::memory_order_release);
			} else {
				g_lookSteadyY.store(y, std::memory_order_release);
				g_lookSteady.store(x, std::memory_order_release);
			}
			return true;
		}

		// The "mouse sweep": a yaw sweep back and forth about the heading it starts from, a fixed count each game frame (TickCommands).
		struct MouseSweep
		{
			std::int32_t counts = 0;          // a frame, signed: the first half pass's direction
			std::uint32_t framesPerPass = 0;  // a full pass, end to end
			std::uint32_t passesLeft = 0;     // full passes still to go
			std::uint32_t framesLeft = 0;     // in the current leg
			bool returning = false;           // the last half pass, back to the start
			bool look = false;                // through "look"'s one-poll step: no input thread (guest and D3D11 modes)
		} sweep;

		/**
		 * @brief "mouse sweep:<counts>:<frames>:<passes>": from the current heading, a half pass of <frames>/2 game frames, then <passes>
		 * full passes of <frames> frames alternating direction, then a half pass back, each frame adding <counts> mouse counts (the sign
		 * is the first direction; x only). It runs on the game frames by itself, so a step that waits (a burst's files, a shot) never
		 * stretches a pass, and it ends where it began. 35 counts a frame is about 1.6 degrees at the default sensitivity. sweep:0
		 * stops it. Without the input thread (guest and D3D11 modes) the counts go through "look"'s one-poll step instead, so they join
		 * the look vector the poll leaves rather than the mouse read.
		 */
		bool StartMouseSweep(std::string_view a_arg, std::string& a_error)
		{
			std::int32_t counts = 0;
			std::uint32_t frames = 0, passes = 0;
			const char* p = a_arg.data();
			const char* const end = p + a_arg.size();
			auto r = std::from_chars(p, end, counts);
			if (r.ec == std::errc{} && r.ptr == end && counts == 0) {
				sweep = {};
				return true;
			}
			if (r.ec == std::errc{} && r.ptr != end && *r.ptr == ':')
				r = std::from_chars(r.ptr + 1, end, frames);
			if (r.ec == std::errc{} && r.ptr != end && *r.ptr == ':')
				r = std::from_chars(r.ptr + 1, end, passes);
			if (r.ec != std::errc{} || r.ptr != end || counts == 0 || frames < 2 || frames % 2 != 0) {
				a_error = fmt::format("'sweep:{}' is not sweep:<counts>:<frames, even>:<passes>, or sweep:0", a_arg);
				return false;
			}
			sweep = { .counts = counts, .framesPerPass = frames, .passesLeft = passes, .framesLeft = frames / 2, .look = !Input::Thread::Running() };
			logger::info("[TEST] mouse sweep: {} counts a frame, {} frames a pass, {} passes, from game snapshot {}{}", counts, frames, passes,
				Snapshot::LastGameId(), sweep.look ? ", through look steps (no input thread)" : "");
			return true;
		}

		/** @brief One game frame of the mouse sweep. */
		void TickMouseSweep()
		{
			if (!sweep.framesLeft)
				return;
			if (sweep.look)
				g_lookStep.fetch_add(sweep.counts, std::memory_order_acq_rel);
			else
				Input::Thread::Inject(sweep.counts, 0);
			if (--sweep.framesLeft)
				return;
			if (sweep.returning) {
				logger::info("[TEST] mouse sweep: done");
				sweep = {};
				return;
			}
			// The next leg turns the other way: a full pass, or once the passes are done, the half pass back to the start (the last
			// pass ended at the side the flip points away from).
			sweep.counts = -sweep.counts;
			if (sweep.passesLeft) {
				--sweep.passesLeft;
				sweep.framesLeft = sweep.framesPerPass;
				return;
			}
			sweep.framesLeft = sweep.framesPerPass / 2;
			sweep.returning = true;
		}

		/**
		 * @brief "mouse": <x>[,<y>] adds mouse counts to the input thread's totals once, as the device would (x right, y down),
		 * rate:<x>[,<y>] adds them continuously, in counts a second (0 stops), or sweep:<counts>:<frames>:<passes> sweeps back and forth
		 * by itself (StartMouseSweep). Unlike "look", the counts reach the game through its mouse read, so the render side sees them
		 * before the game's next poll. A rate runs until a later step stops it, so a step that waits (after a burst) lets it run on: use
		 * a sweep for a bounded turn. Native only (the input thread) but for a sweep, which falls back to "look"; background-safe.
		 */
		bool StartMouse(const std::string& a_arg, std::string& a_error)
		{
			if (a_arg.starts_with("sweep:"))
				return StartMouseSweep(std::string_view(a_arg).substr(6), a_error);
			if (!Input::Thread::Running()) {
				a_error = "the input thread is not running (native mode only)";
				return false;
			}
			const bool rate = a_arg.starts_with("rate:");
			const std::string digits = rate ? a_arg.substr(5) : a_arg;
			std::int32_t x = 0, y = 0;
			const char* const digitsEnd = digits.data() + digits.size();
			auto result = std::from_chars(digits.data(), digitsEnd, x);
			if (result.ec == std::errc{} && result.ptr != digitsEnd && *result.ptr == ',')
				result = std::from_chars(result.ptr + 1, digitsEnd, y);
			if (result.ec != std::errc{} || result.ptr != digitsEnd) {
				a_error = fmt::format("'{}' is not <x>[,<y>] or rate:<x>[,<y>]", a_arg);
				return false;
			}
			if (rate)
				Input::Thread::SetInjectRate(x, y);
			else
				Input::Thread::Inject(x, y);
			return true;
		}

		void AddTask(std::function<void()> a_task);

		// The "route" command's run: its points (x, y), on the main thread once started. One steering task is queued at a time.
		struct RouteRun
		{
			std::vector<std::pair<float, float>> points;
			std::string signal;  // given at the last point
			std::size_t next = 0;
			float distance = 0.0f;
			RE::NiPoint3 last{};
			bool started = false;
			std::chrono::steady_clock::time_point logged{};
			// Stuck on a rock: less than 100 units in a second steers 90 degrees right of the point for a second.
			std::chrono::steady_clock::time_point checked{}, sidestepUntil{};
			RE::NiPoint3 checkedAt{};
			std::atomic<bool> active{ false };
			std::atomic<bool> posted{ false };
		};
		RouteRun& Route()
		{
			static RouteRun route;
			return route;
		}
		// How near a route's point counts as reached.
		constexpr float kRouteReach = 300.0f;

		/**
		 * @brief "route": <signal>:x,y;x,y;... The player runs through the points on the game's auto-move, steering at the next one, and
		 * stops at the last, which gives the signal (wait = "signal:<signal>"). The same path and distance at any frame or update rate.
		 */
		bool StartRoute(const std::string& a_arg, std::string& a_error)
		{
			auto& route = Route();
			if (route.active.load(std::memory_order_acquire)) {
				a_error = "a route is still running";
				return false;
			}
			const auto colon = a_arg.find(':');
			if (colon == std::string::npos || colon == 0) {
				a_error = fmt::format("'{}' is not <signal>:x,y;x,y;...", a_arg);
				return false;
			}
			std::vector<std::pair<float, float>> points;
			std::stringstream list(a_arg.substr(colon + 1));
			for (std::string point; std::getline(list, point, ';');) {
				float x = 0.0f, y = 0.0f;
				if (std::sscanf(point.c_str(), "%f,%f", &x, &y) != 2) {
					a_error = fmt::format("'{}' is not <signal>:x,y;x,y;...", a_arg);
					return false;
				}
				points.emplace_back(x, y);
			}
			if (points.empty()) {
				a_error = "a route needs a point";
				return false;
			}
			// The main thread owns the run once it starts; no steering task is queued while no route runs.
			AddTask([points = std::move(points), signal = a_arg.substr(0, colon)]() mutable {
				auto& run = Route();
				run.points = std::move(points);
				run.signal = std::move(signal);
				run.next = 0;
				run.distance = 0.0f;
				run.started = false;
				run.checked = {};
				run.sidestepUntil = {};
				run.active.store(true, std::memory_order_release);
			});
			return true;
		}

		// The "fly" command's run, on the main thread once started. It steps in the player's update (InstallCommandHooks).
		struct FlyRun
		{
			std::vector<std::pair<float, float>> points;
			std::string signal;       // given at the last point, or once the segment's length is flown
			std::string startSignal;  // given when the player starts moving (after a segment's warp and settle); empty for none
			float speed = 0.0f;       // game units a second
			float height = 0.0f;      // above the ground or water
			std::size_t next = 0;
			float distance = 0.0f;  // along the planned path from its start, so distance / speed is the flight time
			float endDistance = std::numeric_limits<float>::infinity();
			// A segment's start: the player waits at warp until its cell is attached with land, then settle seconds more.
			bool holding = false;
			std::pair<float, float> warp{};
			float settle = 0.0f;
			std::optional<std::chrono::steady_clock::time_point> landed;
			float x = 0.0f, y = 0.0f, z = 0.0f;  // where the flight put the player
			std::uint32_t blocked = 0;            // steps in a row the engine held the player away from there
			bool started = false;
			std::int32_t cellX = 0, cellY = 0;
			std::uint32_t cells = 0;  // exterior cells entered
			std::chrono::steady_clock::time_point began{}, logged{};
			std::atomic<bool> active{ false };
		};
		// Whether InstallCommandHooks hooked the player's update, where a flight steps.
		std::atomic<bool> g_playerHooked{ false };
		FlyRun& Fly()
		{
			static FlyRun fly;
			return fly;
		}

		/** @brief A seeded walk of a_legs points across Tamriel's land, each leg 12 to 40 cells long, from a_from. Deterministic per seed. */
		std::vector<std::pair<float, float>> RandomFlight(std::uint64_t a_seed, std::uint32_t a_legs, std::pair<float, float> a_from)
		{
			constexpr float kCell = 4096.0f;
			// splitmix64, so a seed gives the same points with every compiler.
			std::uint64_t state = a_seed;
			const auto next = [&] {
				std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
				z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
				z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
				return static_cast<float>((z ^ (z >> 31)) >> 11) * (1.0f / 9007199254740992.0f);
			};
			std::vector<std::pair<float, float>> points;
			auto from = a_from;
			while (points.size() < a_legs) {
				// Inside Skyrim's border, roughly cells (-35, -15) to (40, 25). The border region holds the player back past it.
				const std::pair<float, float> to{ (next() * 75.0f - 35.0f) * kCell, (next() * 40.0f - 15.0f) * kCell };
				const float cells = std::hypot(to.first - from.first, to.second - from.second) / kCell;
				if (cells < 12.0f || cells > 40.0f)
					continue;
				points.push_back(to);
				from = to;
			}
			return points;
		}

		/** @brief Where the path from a_from through a_points is a_distance units along it: the point and the index of the leg it is on. */
		std::pair<std::pair<float, float>, std::size_t> PointAlong(std::pair<float, float> a_from, const std::vector<std::pair<float, float>>& a_points, float a_distance)
		{
			auto at = a_from;
			for (std::size_t leg = 0; leg < a_points.size(); ++leg) {
				const auto to = a_points[leg];
				const float length = std::hypot(to.first - at.first, to.second - at.second);
				if (a_distance <= length && length > 0.0f) {
					const float t = a_distance / length;
					return { { at.first + (to.first - at.first) * t, at.second + (to.second - at.second) * t }, leg };
				}
				a_distance -= length;
				at = to;
			}
			return { at, a_points.empty() ? 0 : a_points.size() - 1 };
		}

		/**
		 * @brief "fly": <signal>:<speed>:<height>:x,y;x,y;... or <signal>:<speed>:<height>:random:<seed>:<legs>, then optional
		 * :key=value options. The player is carried in straight lines through the points at <speed> units a second, <height> units above
		 * the ground or water, facing the way it goes, and stops at the last point, which gives the signal. The position is set in each
		 * player update from its game seconds, so the path is the same at any frame rate, and cells attach as the grid shifts. Use it with
		 * "tcl", so nothing collides or falls.
		 *
		 * The flight time is the distance along the planned path over the speed. Options: from=<s> warps the player to the path's point
		 * at that flight time, holds it there until its cell is attached with land and then settle=<s> seconds more (default 10), and
		 * flies on from there; for=<s> ends the flight (and gives the signal) after that much flight time; start=<signal> is given when
		 * the player starts moving. A random path comes from the player's position when the step runs, so a segment of a config's
		 * flight follows the full flight's path.
		 */
		bool StartFly(const std::string& a_arg, std::string& a_error)
		{
			if (Fly().active.load(std::memory_order_acquire)) {
				a_error = "a flight is still running";
				return false;
			}
			if (!g_playerHooked.load(std::memory_order_acquire)) {
				a_error = "the player's update is not hooked (VR)";
				return false;
			}
			char signal[64]{};
			float speed = 0.0f, height = 0.0f;
			int used = 0;
			if (std::sscanf(a_arg.c_str(), "%63[^:]:%f:%f:%n", signal, &speed, &height, &used) != 3 || used == 0 || speed <= 0.0f) {
				a_error = fmt::format("'{}' is not <signal>:<speed>:<height>:x,y;... or <signal>:<speed>:<height>:random:<seed>:<legs>", a_arg);
				return false;
			}
			std::string rest = a_arg.substr(static_cast<std::size_t>(used));
			// Options are the trailing :key=value parts.
			float from = 0.0f, length = 0.0f, settle = 10.0f;
			std::string startSignal;
			while (true) {
				const auto colon = rest.rfind(':');
				if (colon == std::string::npos || rest.find('=', colon) == std::string::npos)
					break;
				const std::string option = rest.substr(colon + 1);
				rest.resize(colon);
				const auto equals = option.find('=');
				const std::string key = option.substr(0, equals), value = option.substr(equals + 1);
				char* end = nullptr;
				const float number = std::strtof(value.c_str(), &end);
				const bool numeric = end && *end == '\0' && !value.empty() && number >= 0.0f;
				if (key == "start" && !value.empty())
					startSignal = value;
				else if ((key == "from" || key == "for" || key == "settle") && numeric)
					(key == "from" ? from : key == "for" ? length :
														   settle) = number;
				else {
					a_error = fmt::format("'{}' is not from=<s>, for=<s>, settle=<s> or start=<signal>", option);
					return false;
				}
			}
			std::vector<std::pair<float, float>> points;
			std::uint64_t seed = 0;
			std::uint32_t legs = 0;
			const bool random = rest.rfind("random:", 0) == 0;
			if (random) {
				unsigned long long s = 0;
				unsigned l = 0;
				if (std::sscanf(rest.c_str() + 7, "%llu:%u", &s, &l) != 2 || l == 0) {
					a_error = fmt::format("'{}' is not random:<seed>:<legs>", rest);
					return false;
				}
				seed = s;
				legs = l;
			} else {
				std::stringstream list(rest);
				for (std::string point; std::getline(list, point, ';');) {
					float x = 0.0f, y = 0.0f;
					if (std::sscanf(point.c_str(), "%f,%f", &x, &y) != 2) {
						a_error = fmt::format("'{}' is not x,y", point);
						return false;
					}
					points.emplace_back(x, y);
				}
				if (points.empty()) {
					a_error = "a flight needs a point";
					return false;
				}
			}
			AddTask([points = std::move(points), signal = std::string(signal), startSignal = std::move(startSignal), speed, height, random, seed, legs, from, length,
						settle]() mutable {
				auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
				if (!player)
					return;
				const auto position = player->GetPosition();
				if (random)
					points = RandomFlight(seed, legs, { position.x, position.y });
				std::string list;
				for (const auto& [x, y] : points)
					list += fmt::format(" ({:.0f}, {:.0f})", x, y);
				logger::info("[Testing] fly: {} points at {:.0f} units a second, {:.0f} above the ground, from ({:.0f}, {:.0f}):{}", points.size(), speed, height,
					position.x, position.y, list);
				auto& run = Fly();
				run.next = 0;
				run.distance = 0.0f;
				run.holding = false;
				run.landed.reset();
				if (from > 0.0f) {
					const auto [at, leg] = PointAlong({ position.x, position.y }, points, from * speed);
					run.next = leg;
					run.distance = from * speed;
					run.warp = at;
					run.holding = true;
					logger::info("[Testing] fly: segment from {:.1f} s{}: warping to ({:.0f}, {:.0f}) on leg {}, settling {:.0f} s once its land is attached", from,
						length > 0.0f ? fmt::format(" for {:.1f} s", length) : std::string(), at.first, at.second, leg + 1, settle);
				} else if (length > 0.0f) {
					logger::info("[Testing] fly: segment from 0 s for {:.1f} s", length);
				}
				run.endDistance = length > 0.0f ? (from + length) * speed : std::numeric_limits<float>::infinity();
				run.settle = settle;
				run.points = std::move(points);
				run.signal = std::move(signal);
				run.startSignal = std::move(startSignal);
				run.speed = speed;
				run.height = height;
				run.z = position.z;
				run.started = false;
				run.cells = 0;
				run.active.store(true, std::memory_order_release);
			});
			return true;
		}

		/**
		 * @brief "window drag:<W>x<H>:<frames>": a frame drag as Windows sends it. WM_ENTERSIZEMOVE, then one SetWindowPos a frame from
		 * the window's size to <W>x<H> (the client area), then WM_EXITSIZEMOVE on the frame after the last step. Render thread.
		 */
		struct Drag
		{
			HWND window = nullptr;
			LONG fromWidth = 0, fromHeight = 0;  // the window's outer size when the drag started
			LONG toWidth = 0, toHeight = 0;      // the outer size for the client area asked for
			std::uint32_t frames = 0;
			std::uint32_t step = 0;  // steps sent so far
			bool active = false;
		};
		Drag dragging;

		/** @brief One frame of a drag. */
		void TickDrag()
		{
			auto& drag = dragging;
			if (!drag.active)
				return;
			if (drag.step >= drag.frames) {
				const bool sent = ::PostMessageW(drag.window, WM_EXITSIZEMOVE, 0, 0);
				logger::info("[TEST] window drag: ended at {}x{} after {} steps ({})", drag.toWidth, drag.toHeight, drag.frames, sent ? "sent" : "failed");
				drag.active = false;
				return;
			}
			++drag.step;
			const auto lerp = [&](LONG a_from, LONG a_to) {
				return a_from + static_cast<LONG>((static_cast<std::int64_t>(a_to) - a_from) * drag.step / drag.frames);
			};
			::SetWindowPos(drag.window, nullptr, 0, 0, lerp(drag.fromWidth, drag.toWidth), lerp(drag.fromHeight, drag.toHeight),
				SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
		}

		/** @brief The a_index-th nearest actor (by distance to the player) that a_filter accepts, or null. Main thread. */
		template <class Filter>
		std::pair<RE::Actor*, float> NearestActor(std::size_t a_index, Filter&& a_filter)
		{
			auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
			auto* lists = CS_ENGINE_READ(Data, Other, RE::ProcessLists::GetSingleton());
			if (!player || !lists)
				return {};
			std::vector<std::pair<float, RE::Actor*>> actors;
			for (auto& handle : lists->highActorHandles) {
				auto actor = handle.get();
				if (actor && actor.get() != player && a_filter(*actor))
					actors.emplace_back(actor->GetPosition().GetDistance(player->GetPosition()), actor.get());
			}
			std::sort(actors.begin(), actors.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			return a_index < actors.size() ? std::pair{ actors[a_index].second, actors[a_index].first } : std::pair<RE::Actor*, float>{};
		}

		/**
		 * @brief Logs where the player and the camera are, the player's cell and the land under the player. Main thread.
		 * A shot that shows the wrong place tells from this whether the player moved (fell through the land) or the frame is wrong.
		 */
		void LogPlace(std::string_view a_why)
		{
			auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
			if (!player)
				return;
			const auto position = player->GetPosition();
			auto* cell = player->GetParentCell();
			std::string cellText = "no cell";
			if (cell) {
				const auto* land = cell->GetRuntimeData().cellLand;
				const bool landLoaded = land && land->loadedData;
				cellText = fmt::format("cell {:08X} {} attached {}, land {}", cell->GetFormID(), cell->IsExteriorCell() ? "exterior" : "interior",
					cell->IsAttached(), !land ? "none" : landLoaded ? "loaded" :
																	  "not loaded");
				if (const auto* exterior = cell->IsExteriorCell() ? cell->GetCoordinates() : nullptr)
					cellText += fmt::format(", grid {},{}", exterior->cellX, exterior->cellY);
			}
			std::string landText = "no land height";
			float landHeight = 0.0f;
			if (auto* tes = CS_ENGINE_READ(Data, Other, RE::TES::GetSingleton()); tes && tes->GetLandHeight(position, landHeight))
				landText = fmt::format("land height {:.0f} ({:+.0f} to the player)", landHeight, position.z - landHeight);
			std::string cameraText;
			if (auto* camera = CS_ENGINE_READ(Camera, Other, RE::PlayerCamera::GetSingleton()); camera && camera->cameraRoot) {
				const auto& at = camera->cameraRoot->world.translate;
				const auto& r = camera->cameraRoot->world.rotate.entry;
				cameraText = fmt::format(", camera {:.0f} {:.0f} {:.0f} rotation ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f}) ({:.2f} {:.2f} {:.2f})", at.x, at.y, at.z,
					r[0][0], r[0][1], r[0][2], r[1][0], r[1][1], r[1][2], r[2][0], r[2][1], r[2][2]);
			}
			// The player's footing: the relevant water height (the water collision update writes it), swimming, and the controller below.
			std::string footingText = "no 3D";
			if (const auto* loaded = player->loadedData)
				footingText = fmt::format("water height {:.0f}", loaded->relevantWaterHeight);
			footingText += fmt::format(", swimming {}, in water {}", player->AsActorState()->IsSwimming(), player->IsInWater());
			// What the character controller stands on: its state, the support Havok reports and the reference that owns the support body.
			if (auto* controller = player->GetCharController()) {
				const auto& surface = controller->surfaceInfo;
				const float* velocity = reinterpret_cast<const float*>(&surface.surfaceVelocity);
				std::string support = "no support body";
				if (const auto* body = controller->supportBody.get()) {
					auto* owner = body->GetCollidable() ? RE::TESHavokUtilities::FindCollidableRef(*body->GetCollidable()) : nullptr;
					support = owner ? fmt::format("support {:08X} ({:08X})", owner->GetFormID(), owner->GetBaseObject() ? owner->GetBaseObject()->GetFormID() : 0) : "support body without a reference";
					// The body's Havok position in game units, its motion type, and the owner's 3D height.
					const auto* at = reinterpret_cast<const float*>(&body->motion.motionState.transform.translation);
					const float scale = RE::bhkWorld::GetWorldScaleInverse();
					support += fmt::format(" at {:.0f} {:.0f} {:.0f} motion {}", at[0] * scale, at[1] * scale, at[2] * scale, static_cast<int>(body->motion.type.underlying()));
					if (const auto* node = owner ? owner->Get3D() : nullptr)
						support += fmt::format(", 3D z {:.1f}", node->world.translate.z);
				}
				const float* out = reinterpret_cast<const float*>(&controller->outVelocity);
				footingText += fmt::format(", step {:.4f} s, out velocity {:.2f} {:.2f} {:.2f}, flags {:08X}, fall time {:.2f}, gravity {:.2f}", controller->stepInfo.deltaTime,
					out[0], out[1], out[2], controller->flags.underlying(), controller->fallTime, controller->gravity);
				footingText += fmt::format(", controller state {} support state {} surface velocity {:.2f} {:.2f} {:.2f}, {}", static_cast<int>(controller->context.currentState),
					surface.supportedState.underlying(), velocity[0], velocity[1], velocity[2], support);
				const float* norm = reinterpret_cast<const float*>(&surface.surfaceNormal);
				footingText += fmt::format(", surface normal {:.2f} {:.2f} {:.2f}, walkable z {:.3f}", norm[0], norm[1], norm[2], controller->zNormal);
				// The controller's size: the shape's radius and height, its centre and scale, and the bound it was sized from.
				const auto& bound = controller->collisionBound;
				footingText += fmt::format(", radius {:.3f} height {:.3f} center {:.2f} scale {:.3f} actor height {:.2f}, bound center {:.1f} {:.1f} {:.1f} extents {:.1f} {:.1f} {:.1f}",
					controller->radius, controller->height, controller->center, controller->scale, controller->actorHeight, bound.center.x, bound.center.y, bound.center.z,
					bound.extents.x, bound.extents.y, bound.extents.z);
				// The proxy's first contact. Havok's hkpRootCdPoint starts with its hkContactPoint: the position, then the separating normal
				// with the distance in w.
				if (auto* proxyController = skyrim_cast<RE::bhkCharProxyController*>(controller)) {
					const auto* proxy = static_cast<const RE::hkpCharacterProxy*>(proxyController->proxy.referencedObject.get());
					// The proxy's phantom position and velocity (Havok units).
					if (proxy && proxy->shapePhantom) {
						const auto* at = reinterpret_cast<const float*>(&proxy->shapePhantom->motionState.transform.translation);
						const auto* v = reinterpret_cast<const float*>(&proxy->velocity);
						footingText += fmt::format(", proxy at {:.3f} {:.3f} {:.3f} velocity {:.3f} {:.3f} {:.3f}", at[0], at[1], at[2], v[0], v[1], v[2]);
						// The phantom's shape: its type, which of the controller's shapes it is, and its world box.
						auto* phantom = const_cast<RE::hkpShapePhantom*>(proxy->shapePhantom);
						const auto* shape = phantom->collidable.shape;
						const auto* owner = shape ? shape->userData : nullptr;
						const int which = owner == controller->shapes[0].get() ? 0 : owner == controller->shapes[1].get() ? 1 :
						                                                                                                    -1;
						RE::hkAabb box;
						phantom->CalcAabb(box);
						const auto* lo = reinterpret_cast<const float*>(&box.min);
						const auto* hi = reinterpret_cast<const float*>(&box.max);
						footingText += fmt::format(", shape type {} controller shape {}, box {:.3f} {:.3f} {:.3f} to {:.3f} {:.3f} {:.3f}", shape ? static_cast<int>(shape->type) : -1,
							which, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
						// A list shape's children: each one's type, whether it is enabled, and its box in the shape's own space.
						if (shape && shape->type == RE::hkpShapeType::kList) {
							const auto* list = static_cast<const RE::hkpListShape*>(shape);
							alignas(16) const float identity[16]{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 };
							for (std::int32_t i = 0; i < list->childInfo.size() && i < 8; ++i) {
								const auto* child = list->childInfo[i].shape;
								const bool enabled = (list->enabledChildren[i / 32] >> (i % 32)) & 1u;
								RE::hkAabb childBox;
								if (child)
									child->GetAabbImpl(*reinterpret_cast<const RE::hkTransform*>(identity), 0.0f, childBox);
								const auto* clo = reinterpret_cast<const float*>(&childBox.min);
								const auto* chi = reinterpret_cast<const float*>(&childBox.max);
								footingText += fmt::format(" <{}: type {} {} {:.3f} {:.3f} {:.3f} to {:.3f} {:.3f} {:.3f}>", i, child ? static_cast<int>(child->type) : -1,
									enabled ? "on" : "off", clo[0], clo[1], clo[2], chi[0], chi[1], chi[2]);
							}
						}
					}
					if (proxy && proxy->manifold.size() > 0) {
						const float* contact = reinterpret_cast<const float*>(proxy->manifold.data());
						footingText += fmt::format(", {} contacts, first at {:.2f} {:.2f} {:.2f} normal {:.2f} {:.2f} {:.2f} distance {:.4f}", proxy->manifold.size(), contact[0],
							contact[1], contact[2], contact[4], contact[5], contact[6], contact[7]);
						// Every contact: the other body's reference and the shape key (the triangle of a mesh). An hkpRootCdPoint is 0x40 bytes:
						// the contact point, collidable A at +0x20 with its key at +0x28, collidable B at +0x30 with its key at +0x38.
						const auto* points = reinterpret_cast<const std::byte*>(proxy->manifold.data());
						for (std::int32_t i = 0; i < proxy->manifold.size() && i < 6; ++i) {
							const auto* point = points + i * 0x40;
							const float* p = reinterpret_cast<const float*>(point);
							const auto* collidable = *reinterpret_cast<RE::hkpCollidable* const*>(point + 0x30);
							const auto key = *reinterpret_cast<const std::uint32_t*>(point + 0x38);
							auto* owner = collidable ? RE::TESHavokUtilities::FindCollidableRef(*collidable) : nullptr;
							footingText += fmt::format(" [{}: {:08X} key {:X} at {:.3f} {:.3f} {:.3f} n {:.2f} {:.2f} {:.2f} d {:.4f}]", i, owner ? owner->GetFormID() : 0, key, p[0], p[1],
								p[2], p[4], p[5], p[6], p[7]);
						}
					}
				}
			}
			logger::info("[TEST] place at {}: player {:.0f} {:.0f} {:.0f}{}, {}; {}; {}", a_why, position.x, position.y, position.z, cameraText, cellText, landText, footingText);
		}

		bool IsFemale(RE::Actor& a_actor)
		{
			auto* base = a_actor.GetActorBase();
			return base && !a_actor.IsDead() && base->IsFemale();
		}

		/** @brief Places the player a_distance in front of a_actor and a_side to its right, facing it. Main thread. */
		RE::NiPoint3 PlaceInFront(RE::PlayerCharacter* a_player, RE::Actor* a_actor, float a_distance, float a_side)
		{
			const float heading = a_actor->GetAngleZ();
			auto position = a_actor->GetPosition();
			position.x += std::sin(heading) * a_distance + std::cos(heading) * a_side;
			position.y += std::cos(heading) * a_distance - std::sin(heading) * a_side;
			a_player->SetPosition(position, true);
			a_player->SetHeading(heading + RE::NI_PI);
			return position;
		}

		// The commands' game work runs through the game-thread queue, on the main thread after the frame's jobs (MainTick). There the
		// engine is on one thread and its serving thread is idle, so a coc shows the loading screen as the console's does. SKSE's
		// tasks run in a frame job ("Main render end"): a coc there loads the cells inside the frame-job wait, with no loading
		// screen and no Present.
		void AddTask(std::function<void()> a_task)
		{
			GameThread::Write(GameWrite::kTestCommand, std::move(a_task));
		}

		/**
		 * @brief "cast": <spell form ID>,<left|right>[,<hold seconds>]. The player casts a spell from a hand as a player does: the spell
		 * equipped and the hands drawn, then the hand's attack button pressed, held and released as mouse events. One cast at a time.
		 */
		class Cast
		{
		public:
			static bool Start(const std::string& a_arg, std::string& a_error)
			{
				char hand[16]{};
				unsigned formId = 0;
				float hold = 1.0f;
				if (std::sscanf(a_arg.c_str(), "%x,%15[a-z],%f", &formId, hand, &hold) < 2 || (std::strcmp(hand, "left") && std::strcmp(hand, "right"))) {
					a_error = fmt::format("'{}' is not <spell form ID>,<left|right>[,<hold seconds>]", a_arg);
					return false;
				}
				state = { formId, std::strcmp(hand, "left") == 0, hold, std::chrono::steady_clock::now(), Phase::Equip };
				return true;
			}

			/**
			 * @brief "attack": <left|right>[,<hold seconds>]. As "cast" with what the hand already holds: the weapons drawn, then the
			 * hand's attack button pressed, held and released. A bow draws while held and fires at the release.
			 */
			static bool StartAttack(const std::string& a_arg, std::string& a_error)
			{
				char hand[16]{};
				float hold = 0.2f;
				if (std::sscanf(a_arg.c_str(), "%15[a-z],%f", hand, &hold) < 1 || (std::strcmp(hand, "left") && std::strcmp(hand, "right"))) {
					a_error = fmt::format("'{}' is not <left|right>[,<hold seconds>]", a_arg);
					return false;
				}
				state = { 0, std::strcmp(hand, "left") == 0, hold, std::chrono::steady_clock::now(), Phase::Equip };
				return true;
			}

			static void OnFrame()
			{
				if (state.phase == Phase::Idle)
					return;
				const float since = std::chrono::duration<float>(std::chrono::steady_clock::now() - state.start).count();
				switch (state.phase) {
				case Phase::Equip:
					AddTask([formId = state.formId, left = state.left] {
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						if (formId == 0) {
							// "attack": the hands keep what they hold.
							if (player)
								player->DrawWeaponMagicHands(true);
							return;
						}
						auto* spell = RE::TESForm::LookupByID<RE::SpellItem>(formId);
						// Skyrim.esm's LeftHand and RightHand equip slots.
						const auto* slot = RE::TESForm::LookupByID<RE::BGSEquipSlot>(left ? 0x13F43 : 0x13F42);
						if (!player || !spell || !slot) {
							logger::warn("[TEST] cast: no spell {:08X}", formId);
							return;
						}
						RE::ActorEquipManager::GetSingleton()->EquipSpell(player, spell, slot);
						player->DrawWeaponMagicHands(true);
					});
					state.phase = Phase::Draw;
					return;
				case Phase::Draw:
					if (since < kDrawSeconds)
						return;
					Send(state.left, 1.0f, 0.0f);
					state.phase = Phase::Hold;
					return;
				case Phase::Hold:
					{
						const float held = since - kDrawSeconds;
						if (held < state.hold) {
							Send(state.left, 1.0f, held);
							return;
						}
						Send(state.left, 0.0f, held);
						if (state.formId)
							logger::info("[TEST] cast: {:08X} released after {:.2f} s", state.formId, held);
						else
							logger::info("[TEST] attack: {} hand released after {:.2f} s", state.left ? "left" : "right", held);
						state.phase = Phase::Idle;
						return;
					}
				default:
					return;
				}
			}

		private:
			enum class Phase
			{
				Idle,
				Equip,
				Draw,
				Hold
			};
			struct State
			{
				std::uint32_t formId = 0;
				bool left = false;
				float hold = 0.0f;
				std::chrono::steady_clock::time_point start;
				Phase phase = Phase::Idle;
			};
			static constexpr float kDrawSeconds = 1.5f;
			static State state;  // defined after the class: Clang needs State's member initializers complete

			/** @brief One mouse button event for the hand's attack (the left button is the left hand's), on the main thread. */
			static void Send(bool a_left, float a_value, float a_held)
			{
				AddTask([a_left, a_value, a_held] {
					auto* events = RE::UserEvents::GetSingleton();
					auto* devices = RE::BSInputDeviceManager::GetSingleton();
					if (!events || !devices)
						return;
					// The input queue owns its events and reuses them, so this one is left to the heap.
					RE::InputEvent* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kMouse, a_left ? events->leftAttack : events->rightAttack, a_left ? 0u : 1u, a_value, a_held);
					if (event)
						devices->SendEvent(&event);
				});
			}
		};
		Cast::State Cast::state;

		/** @brief "<frames>:<amount>": a move or turn spread over that many frames. */
		bool ParseMotion(const std::string& a_arg, Motion& a_motion, std::string& a_error)
		{
			unsigned frames = 0;
			float amount = 0.0f;
			if (std::sscanf(a_arg.c_str(), "%u:%f", &frames, &amount) != 2) {
				a_error = fmt::format("'{}' is not <frames>:<amount per frame>", a_arg);
				return false;
			}
			a_motion = { frames, amount };
			return true;
		}

		bool ConsoleCommand(const std::string& a_line, std::string& a_error)
		{
			if (a_line.empty()) {
				a_error = "no console command";
				return false;
			}
			AddTask([a_line] {
				const auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
				if (auto* script = factory ? static_cast<RE::Script*>(factory->Create()) : nullptr) {
					script->SetCommand(a_line);
					script->CompileAndRun(nullptr);
					delete script;
				}
			});
			return true;
		}

		/** @brief The model path of a load screen's object, or empty. */
		std::string LoadScreenModel(const RE::TESLoadScreen::LoadNIFData* a_data)
		{
			const auto* nif = a_data ? a_data->loadNIF : nullptr;
			const auto* model = nif ? nif->As<RE::TESModel>() : nullptr;
			return model && model->GetModel() ? std::string(model->GetModel()) : std::string{};
		}

		/** @brief The open loading menu's load screen model, or empty. */
		std::string ShownLoadScreenModel()
		{
			auto* ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton());
			const auto menu = ui ? ui->GetMenu<RE::LoadingMenu>() : nullptr;
			const auto* screen = menu ? menu->GetRuntimeData().loadScreen : nullptr;
			return screen ? LoadScreenModel(screen->loadNIFData) : std::string{};
		}

		/** @brief Each load screen's own object, kept from the first call, as "loadscreen" points every screen at one. */
		std::map<RE::TESLoadScreen*, RE::TESLoadScreen::LoadNIFData*>& OwnLoadScreens(RE::TESDataHandler& a_data)
		{
			static std::map<RE::TESLoadScreen*, RE::TESLoadScreen::LoadNIFData*> own;
			if (own.empty())
				for (auto* screen : a_data.GetFormArray<RE::TESLoadScreen>())
					if (screen)
						own[screen] = screen->loadNIFData;
			return own;
		}

		/**
		 * @brief "loadscreens <frames>[,<model substring>]": the Mist Menu shows every distinct load screen model (or each whose path holds
		 * the substring, any case) in turn, <frames> frames each, as LoadingMenu
		 * shows the one it picks (AE 0x140935870 calls the setup below with the screen's object data). Run it at the main menu, where the
		 * Mist Menu is open and no load replaces the model. Raises signal 900 (a step's wait = "signal:900") once the last model had
		 * its frames.
		 */
		class LoadScreenCycle
		{
		public:
			static bool Start(const std::string& a_arg, std::string& a_error)
			{
				const auto comma = a_arg.find(',');
				const std::string count = a_arg.substr(0, comma);
				const auto lower = [](std::string a_text) {
					std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					return a_text;
				};
				const std::string filter = comma == std::string::npos ? std::string{} : lower(a_arg.substr(comma + 1));
				std::uint32_t frames = 0;
				const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), frames);
				auto* data = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton());
				if (error != std::errc{} || end != count.data() + count.size() || !frames || !data) {
					a_error = fmt::format("loadscreens '{}' needs the frames each model shows (and a model substring) and loaded data", a_arg);
					return false;
				}
				// One entry per model path, in path order, so two runs show the same sequence.
				std::map<std::string, const RE::TESLoadScreen::LoadNIFData*> byModel;
				for (const auto& [screen, nif] : OwnLoadScreens(*data))
					if (const auto model = LoadScreenModel(nif); !model.empty() && lower(model).find(filter) != std::string::npos)
						byModel.try_emplace(model, nif);
				std::scoped_lock lock(mutex);
				models.clear();
				for (const auto& [model, nif] : byModel)
					models.emplace_back(model, nif);
				framesEach = frames;
				left = 0;
				next = 0;
				done = models.empty();
				logger::info("[TEST] loadscreens: {} distinct models, {} frames each", models.size(), frames);
				return true;
			}

			/** @brief Once a frame: the next model when the current one had its frames. */
			static void OnFrame()
			{
				std::scoped_lock lock(mutex);
				if (done || models.empty() || (left && --left))
					return;
				if (next == models.size()) {
					done = true;
					logger::info("[TEST] loadscreens: all {} models shown", models.size());
					auto& registry = Commands();
					std::scoped_lock signalLock(registry.mutex);
					registry.signals.insert("900");
					return;
				}
				const auto index = next++;
				left = framesEach;
				AddTask([index, model = models[index].first, nif = models[index].second, count = models.size()] {
					logger::info("[TEST] loadscreens: model {} of {}: {}", index + 1, count, model);
					Show(*nif);
				});
			}

		private:
			/** @brief Main thread. The Mist Menu's load screen model setup (SE 51454, AE 52313) with a screen's object data. */
			static void Show(const RE::TESLoadScreen::LoadNIFData& a_nif)
			{
				auto* mist = RE::MistMenu::GetSingleton();
				const auto* model = a_nif.loadNIF ? a_nif.loadNIF->As<RE::TESModel>() : nullptr;
				if (!mist || !model) {
					logger::warn("[TEST] loadscreens: no Mist Menu or no model");
					return;
				}
				// The setup does nothing while a model shows; it detaches the shown one itself.
				mist->GetFlagData().showLoadScreen = false;
				// TESLoadScreen's rotation in degrees, as LoadingMenu's pick turns it into radians (AE 0x14033af60, the exe's 0x3C8EFA35).
				constexpr float kRadians = std::bit_cast<float>(0x3C8EFA35u);
				const float rotation[3]{ a_nif.rotationConstraints[0] * kRadians, a_nif.rotationConstraints[1] * kRadians, a_nif.rotationConstraints[2] * kRadians };
				const char* cameraPath = a_nif.cameraPath.model.c_str();  // TESModel::GetModel's body; Clang devirtualizes the call to a symbol CommonLib does not define
				using Setup = void (*)(const RE::TESModel*, float, const float*, const float*, const char*, float, float);
				static const REL::Relocation<Setup> setup{ RELOCATION_ID(51454, 52313) };
				setup(model, a_nif.initialScale, rotation, a_nif.initialTranslationOffset, cameraPath ? cameraPath : "", static_cast<float>(a_nif.rotationOffsetConstraints[0]),
					static_cast<float>(a_nif.rotationOffsetConstraints[1]));
			}

			static inline std::mutex mutex;
			static inline std::vector<std::pair<std::string, const RE::TESLoadScreen::LoadNIFData*>> models;
			static inline std::uint32_t framesEach = 0, left = 0;
			static inline std::size_t next = 0;
			static inline bool done = false;
		};

		/**
		 * @brief The "loadscreen" command with a model path substring. Every load screen shows the object of the first one whose model holds
		 * it, so the next loads show that model whichever screen the game picks.
		 */
		bool ForceLoadScreen(const std::string& a_arg, std::string& a_error)
		{
			auto* data = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton());
			if (!data || a_arg.empty()) {
				a_error = "a load screen needs a model substring and loaded data";
				return false;
			}
			const auto lower = [](std::string a_text) {
				std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				return a_text;
			};
			auto& screens = data->GetFormArray<RE::TESLoadScreen>();
			auto& own = OwnLoadScreens(*data);
			RE::TESLoadScreen::LoadNIFData* chosen = nullptr;
			std::string model;
			for (auto* screen : screens) {
				if (!screen)
					continue;
				if (lower(model = LoadScreenModel(own[screen])).find(lower(a_arg)) != std::string::npos) {
					chosen = own[screen];
					break;
				}
			}
			if (!chosen) {
				a_error = fmt::format("no load screen's model holds '{}'", a_arg);
				return false;
			}
			for (auto* screen : screens)
				if (screen)
					screen->loadNIFData = chosen;
			logger::info("[TEST] loadscreen: {} load screens show {}", screens.size(), model);
			return true;
		}

		/**
		 * @brief An engine render target by RE::RENDER_TARGETS index, or one of a few names: framebuffer, main, normal, motion,
		 * shadowmask, sao, indirect, vl (the half-resolution volumetric lighting), ssr, or cube0 to cube5 (a face of the water reflection
		 * cube: ScreenshotFeature::kCubeFaceTarget + the face). -1 when it is neither.
		 */
		std::int32_t EngineTargetOf(std::string_view a_text)
		{
			if (a_text.size() == 5 && a_text.starts_with("cube") && a_text[4] >= '0' && a_text[4] <= '5')
				return ScreenshotFeature::kCubeFaceTarget + (a_text[4] - '0');
			using T = RE::RENDER_TARGETS::RENDER_TARGET;
			static constexpr std::pair<std::string_view, T> kNames[] = { { "framebuffer", T::kFRAMEBUFFER }, { "main", T::kMAIN },
				{ "normal", T::kNORMAL_TAAMASK_SSRMASK }, { "motion", T::kMOTION_VECTOR }, { "shadowmask", T::kSHADOW_MASK }, { "sao", T::kSAO },
				{ "indirect", T::kINDIRECT }, { "vl", T::kVOLUMETRIC_LIGHTING_HALF_RES }, { "ssr", T::kSSR } };
			for (const auto& [name, target] : kNames)
				if (a_text == name)
					return static_cast<std::int32_t>(target);
			std::int32_t index = -1;
			const auto [end, parsed] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), index);
			if (parsed != std::errc{} || end != a_text.data() + a_text.size() || index < 0 || index >= static_cast<std::int32_t>(T::kTOTAL))
				return -1;
			return index;
		}

		/**
		 * @brief Refuses an engine target with no memory this session (EngineTargetSet's unbacked set): a capture of one would be a GPU use
		 * of it, fatal in the render graph's modes. Its replacement is a graph resource, which a capture cannot name.
		 */
		bool Backed(std::int32_t a_target, std::string_view a_command, std::string& a_error)
		{
			if (a_target >= ScreenshotFeature::kCubeFaceTarget)
				return true;
			const auto ref = RenderGraph::Engine::Targets::Colour(static_cast<std::uint32_t>(a_target));
			if (!RenderGraph::Engine::Targets::Unbacked(ref))
				return true;
			a_error = fmt::format("{}: engine target {} has no memory this session ({})", a_command, a_target,
				RenderGraph::Engine::Targets::UnbackedReason(ref));
			return false;
		}

		/**
		 * @brief "shot": <name>[@<target>], a PNG of the frame (shots/<name>.png), or with a target, of that engine render target as the
		 * frame left it (EngineTargetOf: an index or a name), for reading back a frame's intermediate results.
		 */
		bool Shot(const std::string& a_arg, std::string& a_error)
		{
			const auto at = a_arg.find('@');
			const std::string name = a_arg.substr(0, at);
			std::int32_t target = -1;
			if (at != std::string::npos) {
				target = EngineTargetOf(std::string_view(a_arg).substr(at + 1));
				if (target < 0) {
					a_error = fmt::format("shot '{}': the target is an engine render target's index or framebuffer, main, normal, motion, shadowmask, sao, indirect, vl, ssr or cube0-cube5",
						a_arg);
					return false;
				}
				if (!Backed(target, fmt::format("shot '{}'", a_arg), a_error))
					return false;
			}
			if (name.empty()) {
				a_error = "a shot needs a name";
				return false;
			}
			if (const auto model = ShownLoadScreenModel(); !model.empty())
				logger::info("[TEST] shot {} with the loading menu showing {}", name, model);
			auto directory = RunDirectory();
			directory = directory.empty() ? logger::log_directory().value_or(std::filesystem::path{}) / "dclf-shots" : directory / "shots";
			std::error_code error;
			std::filesystem::create_directories(directory, error);
			// Inside a game update the shot renders the next update's snapshot, the first with this step's work in it (the
			// steps' game work runs after the update). A repeated or older snapshot is not shot. Outside an update (the main menu, a
			// loading screen), the next frame.
			const std::uint64_t minSnapshot = Snapshot::InGameUpdate() ? Snapshot::LastGameId() + 1 : 0;
			globals::features::screenshotFeature.RequestCapture(directory / (name + ".png"), minSnapshot, target);
			logger::info("[TEST] shot {} asked at game snapshot {}: renders snapshot {} or newer{}", name, Snapshot::LastGameId(), minSnapshot,
				target >= 0 ? fmt::format(", engine target {}", target) : std::string());
			LogPlace(fmt::format("shot {}", name));
			auto& run = Run();
			std::scoped_lock lock(run.mutex);
			run.shots.push_back(name);
			return true;
		}

		/**
		* @brief "flicker-watch": `<name>[:<threshold>][:record]`, a flicker watch into <run>/bursts/<name> (ScreenshotBurst's Watch): every
		* rendered frame until the game exits, scored as it arrives; a tile spike over the threshold (default 20, 8-bit luma) logs an event,
		* adds a line to events.jsonl and saves PNGs of the frames around it. `record` also keeps every frame's grid and drawn camera in
		* record/, for scoring the run again offline. For interactive runs: it takes the Presents for good.
		*/
		bool FlickerWatch(const std::string& a_arg, std::string& a_error)
		{
			auto rest = std::string_view(a_arg);
			const auto take = [&rest] {
				const auto colon = rest.find(':');
				const auto part = rest.substr(0, colon);
				rest = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
				return part;
			};
			const std::string name(take());
			float threshold = 20.0f;
			bool record = false;
			while (!rest.empty()) {
				const auto part = take();
				if (part == "record") {
					record = true;
					continue;
				}
				const auto [end, parsed] = std::from_chars(part.data(), part.data() + part.size(), threshold);
				if (parsed != std::errc{} || end != part.data() + part.size() || !(threshold >= 1.0f && threshold <= 255.0f)) {
					a_error = fmt::format("flicker-watch '{}': '{}' is neither a threshold of 1-255 nor 'record'", a_arg, part);
					return false;
				}
			}
			const bool nameOk = !name.empty() && std::ranges::all_of(name, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
			if (!nameOk) {
				a_error = fmt::format("flicker-watch '{}': expected <name>[:<threshold>][:record], a name of letters, digits, '-' and '_'", a_arg);
				return false;
			}
			auto directory = RunDirectory();
			directory = (directory.empty() ? logger::log_directory().value_or(std::filesystem::path{}) / "dclf-shots" : directory) / "bursts" / name;
			std::error_code error;
			std::filesystem::create_directories(directory, error);
			const std::uint64_t minSnapshot = Snapshot::InGameUpdate() ? Snapshot::LastGameId() + 1 : 0;
			globals::features::screenshotFeature.RequestWatch(directory, threshold, record, minSnapshot);
			logger::info("[TEST] flicker watch {} asked at game snapshot {}, threshold {:.1f}{}", name, Snapshot::LastGameId(), threshold,
				record ? ", recording every frame" : "");
			return true;
		}

		/**
		* @brief "burst": `<name>:<count>[:grid][@<target>]`, captures of count consecutive rendered frames into <run>/bursts/<name>
		* (ScreenshotBurst): burst.json, grid.bin and a PNG of each frame (not with `grid`). The harness scores their frame-to-frame
		* changes. With a target (EngineTargetOf), each capture is that engine render target as the frame left it.
		*/
		bool Burst(const std::string& a_arg, std::string& a_error)
		{
			const auto at = a_arg.find('@');
			const std::string spec = a_arg.substr(0, at);
			std::int32_t target = -1;
			if (at != std::string::npos && (target = EngineTargetOf(std::string_view(a_arg).substr(at + 1))) < 0) {
				a_error = fmt::format("burst '{}': the target is an engine render target's index or a name EngineTargetOf knows", a_arg);
				return false;
			}
			if (target >= 0 && !Backed(target, fmt::format("burst '{}'", a_arg), a_error))
				return false;
			const auto first = spec.find(':');
			const auto name = spec.substr(0, first);
			std::string count = first == std::string::npos ? std::string{} : spec.substr(first + 1);
			bool png = true;
			if (const auto second = count.find(':'); second != std::string::npos) {
				if (count.substr(second + 1) != "grid") {
					a_error = fmt::format("burst '{}': the third part may only be 'grid'", a_arg);
					return false;
				}
				png = false;
				count.resize(second);
			}
			std::uint32_t frames = 0;
			const auto [end, parsed] = std::from_chars(count.data(), count.data() + count.size(), frames);
			const bool nameOk = !name.empty() && std::ranges::all_of(name, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
			if (!nameOk || parsed != std::errc{} || end != count.data() + count.size() || frames < 3 || frames > 600) {
				a_error = fmt::format("burst '{}': expected <name>:<count>[:grid], a name of letters, digits, '-' and '_' and a count of 3-600", a_arg);
				return false;
			}
			auto directory = RunDirectory();
			directory = (directory.empty() ? logger::log_directory().value_or(std::filesystem::path{}) / "dclf-shots" : directory) / "bursts" / name;
			std::error_code error;
			std::filesystem::create_directories(directory, error);
			// As a shot: inside a game update, from the next update's snapshot.
			const std::uint64_t minSnapshot = Snapshot::InGameUpdate() ? Snapshot::LastGameId() + 1 : 0;
			globals::features::screenshotFeature.RequestBurst(directory, frames, png, minSnapshot, target);
			logger::info("[TEST] burst {} of {} frames asked at game snapshot {}: from snapshot {} on{}", name, frames, Snapshot::LastGameId(), minSnapshot,
				target >= 0 ? fmt::format(", engine target {}", target) : std::string());
			return true;
		}

		// "window inactive:<ms>": while set, the game's GetActiveWindow import returns no window, as it does for a game that lost the
		// foreground, so the engine's message loop skips Main::Update.
		std::atomic<bool> g_testInactive{ false };
		HWND(WINAPI* g_getActiveWindow)() = nullptr;

		HWND WINAPI TestGetActiveWindow()
		{
			return g_testInactive.load(std::memory_order_acquire) ? nullptr : g_getActiveWindow();
		}

		bool Window(const std::string& a_arg, std::string& a_error)
		{
			DXGI_SWAP_CHAIN_DESC desc{};
			const HWND window = globals::d3d::swapChain && SUCCEEDED(globals::d3d::swapChain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
			if (!window) {
				a_error = "the game has no swap chain window yet";
				return false;
			}
			unsigned width = 0, height = 0, frames = 0;
			bool done = false;
			if (a_arg.starts_with("drag:")) {
				if (std::sscanf(a_arg.c_str(), "drag:%ux%u:%u", &width, &height, &frames) != 3 || !width || !height || !frames) {
					a_error = fmt::format("'{}' is not drag:<W>x<H>:<frames>", a_arg);
					return false;
				}
				if (dragging.active) {
					a_error = "a window drag is still running";
					return false;
				}
				RECT outer{};
				if (!::GetWindowRect(window, &outer)) {
					a_error = "the window's size cannot be read";
					return false;
				}
				RECT rect{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
				::AdjustWindowRectEx(&rect, static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_STYLE)), FALSE, static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_EXSTYLE)));
				dragging = { window, outer.right - outer.left, outer.bottom - outer.top, rect.right - rect.left, rect.bottom - rect.top, frames, 0, true };
				// Posted before the first step, so the window thread sees the drag start first, as in a real drag.
				done = ::PostMessageW(window, WM_ENTERSIZEMOVE, 0, 0);
			} else if (a_arg == "minimize" || a_arg == "restore") {
				done = ::PostMessageW(window, WM_SYSCOMMAND, a_arg == "minimize" ? SC_MINIMIZE : SC_RESTORE, 0);
			} else if (a_arg.starts_with("minimize:")) {
				// Minimized for the time, then restored from a thread: the steps count game updates, which may stop while minimized,
				// so a later restore step might never run.
				unsigned ms = 0;
				if (std::sscanf(a_arg.c_str(), "minimize:%u", &ms) != 1 || !ms) {
					a_error = fmt::format("'{}' is not minimize:<ms>", a_arg);
					return false;
				}
				done = ::PostMessageW(window, WM_SYSCOMMAND, SC_MINIMIZE, 0);
				std::thread([window, ms] {
					::Sleep(ms);
					const bool back = ::PostMessageW(window, WM_SYSCOMMAND, SC_RESTORE, 0);
					logger::info("[TEST] window restored after {} ms minimized: {}", ms, back ? "sent" : "failed");
				}).detach();
			} else if (a_arg.starts_with("inactive:")) {
				// A tab-out as the engine sees it, in a run that keeps bAlwaysActive on: bAlwaysActive off, WM_ACTIVATE inactive and no
				// active window for the game, so Main::SetActive(false) pauses the timer and the message loop skips Main::Update; after
				// the time, all three back.
				unsigned ms = 0;
				if (std::sscanf(a_arg.c_str(), "inactive:%u", &ms) != 1 || !ms) {
					a_error = fmt::format("'{}' is not inactive:<ms>", a_arg);
					return false;
				}
				auto* always = RE::GetINISetting("bAlwaysActive:General");
				if (!always) {
					a_error = "bAlwaysActive:General is not a setting";
					return false;
				}
				if (!g_getActiveWindow) {
					const auto previous = SKSE::PatchIAT(&TestGetActiveWindow, "user32.dll", "GetActiveWindow");
					if (!previous) {
						a_error = "the game's GetActiveWindow import could not be patched";
						return false;
					}
					g_getActiveWindow = reinterpret_cast<HWND(WINAPI*)()>(previous);
				}
				always->data.b = false;
				g_testInactive.store(true, std::memory_order_release);
				done = ::PostMessageW(window, WM_ACTIVATE, WA_INACTIVE, 0);
				std::thread([window, always, ms] {
					::Sleep(ms);
					always->data.b = true;
					g_testInactive.store(false, std::memory_order_release);
					const bool back = ::PostMessageW(window, WM_ACTIVATE, WA_ACTIVE, 0);
					logger::info("[TEST] window active again after {} ms: {}", ms, back ? "sent" : "failed");
				}).detach();
			} else if (a_arg == "background") {
				done = ::SetForegroundWindow(::GetShellWindow());
			} else if (a_arg == "foreground") {
				done = ::SetForegroundWindow(window);
			} else if (std::sscanf(a_arg.c_str(), "%ux%u", &width, &height) == 2 && width && height) {
				// The client area at that size, the frame around it as the window's style draws it.
				RECT rect{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
				::AdjustWindowRectEx(&rect, static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_STYLE)), FALSE, static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_EXSTYLE)));
				done = ::SetWindowPos(window, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
			} else {
				a_error = fmt::format("'{}' is not minimize, minimize:<ms>, restore, background, foreground, inactive:<ms>, <W>x<H> or drag:<W>x<H>:<frames>", a_arg);
				return false;
			}
			logger::info("[TEST] window {}: {}", a_arg, done ? "sent" : "failed");
			return true;
		}

		/** @brief A weather by editor id, else by hex form id. Null with a_error set when there is none. */
		RE::TESWeather* FindWeather(const std::string& a_arg, std::string& a_error)
		{
			RE::TESWeather* weather = nullptr;
			std::string known;
			if (auto* data = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton())) {
				for (auto* candidate : data->GetFormArray<RE::TESWeather>()) {
					if (!candidate)
						continue;
					const char* name = candidate->GetFormEditorID();
					if (name && *name && _stricmp(name, a_arg.c_str()) == 0)
						weather = candidate;
					known += fmt::format("{}{:08X} {}", known.empty() ? "" : ", ", candidate->GetFormID(), name && *name ? name : "?");
				}
			}
			if (!weather) {
				char* end = nullptr;
				const auto id = static_cast<RE::FormID>(std::strtoul(a_arg.c_str(), &end, 16));
				if (end && *end == '\0')
					weather = RE::TESForm::LookupByID<RE::TESWeather>(id);
			}
			if (!weather)
				a_error = fmt::format("no weather '{}'. Loaded weathers: {}", a_arg, known);
			return weather;
		}

		bool Weather(const std::string& a_arg, std::string& a_error)
		{
			auto* editor = EditorWindow::GetSingleton();
			if (a_arg == "off") {
				editor->UnlockWeather();
				return true;
			}
			auto* weather = FindWeather(a_arg, a_error);
			if (!weather)
				return false;
			logger::info("[TEST] weather {:08X} {}", weather->GetFormID(), weather->GetFormEditorID() ? weather->GetFormEditorID() : "?");
			// The CS editor's lock holds it against scripts and climate timers; the console's fw depends on frame timing.
			editor->LockWeatherForUser(weather);
			return true;
		}

		bool SetFeature(const std::string& a_arg, std::string& a_error)
		{
			// "<ShortName>=0|1".
			const auto equals = a_arg.rfind('=');
			if (equals == std::string::npos) {
				a_error = fmt::format("'{}' is not <ShortName>=0|1", a_arg);
				return false;
			}
			const std::string name = a_arg.substr(0, equals);
			const std::string value = a_arg.substr(equals + 1);
			const auto& list = Feature::GetFeatureList();
			if (std::ranges::none_of(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == name; })) {
				a_error = fmt::format("no feature '{}'", name);
				return false;
			}
			globals::state->SetFeatureDisabled(name, value == "0");
			return true;
		}

		// A key segment names an object member, or with "[n]" an array element. A member name matches with its spaces
		// dropped ("CODBloom" names "COD Bloom"). A segment absent from an object passes through the object's "settings"
		// member, which is where PostProcessing keeps each sub-effect's settings.
		json* FindSettingMember(json& a_object, std::string_view a_name, std::string& a_path)
		{
			if (!a_object.is_object())
				return nullptr;
			if (const auto exact = a_object.find(std::string(a_name)); exact != a_object.end()) {
				a_path += a_name;
				return &*exact;
			}
			const auto withoutSpaces = [](std::string_view a_text) {
				std::string out;
				std::ranges::copy_if(a_text, std::back_inserter(out), [](char a_char) { return a_char != ' '; });
				return out;
			};
			json* match = nullptr;
			for (auto& [key, member] : a_object.items()) {
				if (withoutSpaces(key) != a_name)
					continue;
				if (match)
					return nullptr;  // ambiguous
				match = &member;
				a_path += key;
			}
			if (match)
				return match;
			if (const auto nested = a_object.find("settings"); nested != a_object.end() && nested->is_object()) {
				const auto size = a_path.size();
				a_path += "settings.";
				if (auto* found = FindSettingMember(*nested, a_name, a_path))
					return found;
				a_path.resize(size);
			}
			return nullptr;
		}

		/** @brief The value a_key ("a.b[3].c") names inside a_settings, or null. a_path gets the key with the names as stored. */
		json* FindSettingByKey(json& a_settings, std::string_view a_key, std::string& a_path)
		{
			json* current = &a_settings;
			std::size_t at = 0;
			while (at <= a_key.size()) {
				const auto end = std::min(a_key.find('.', at), a_key.size());
				const auto segment = a_key.substr(at, end - at);
				const auto bracket = segment.find('[');
				const auto name = segment.substr(0, bracket);
				if (name.empty())
					return nullptr;
				if (!a_path.empty())
					a_path += '.';
				current = FindSettingMember(*current, name, a_path);
				if (!current)
					return nullptr;
				// Then each "[n]" in turn.
				for (auto open = bracket; open != std::string_view::npos; open = segment.find('[', open)) {
					const auto close = segment.find(']', open);
					if (close == std::string_view::npos)
						return nullptr;
					std::size_t index = 0;
					const auto digits = segment.substr(open + 1, close - open - 1);
					const auto [parsedEnd, error] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
					if (digits.empty() || error != std::errc{} || parsedEnd != digits.data() + digits.size() || !current->is_array() || index >= current->size())
						return nullptr;
					current = &(*current)[index];
					a_path += fmt::format("[{}]", index);
					open = close + 1;
					if (open < segment.size() && segment[open] != '[')
						return nullptr;
				}
				at = end + 1;
			}
			return current;
		}

		/** @brief "<ShortName>={...}": a_object merged into the feature's settings JSON, applied once, as a preset button writes. */
		/** @brief Whether a_value can replace a_current: the same JSON type, any number for a number. A null setting takes anything. */
		bool SameSettingType(const json& a_current, const json& a_value)
		{
			if (a_current.is_null())
				return true;
			if (a_current.is_number() && a_value.is_number())
				return true;
			return a_current.type() == a_value.type();
		}

		/** @brief Loads a_settings into a_feature. A throw puts a_previous back and reports it as a_error. */
		bool ApplySettings(Feature& a_feature, json& a_settings, json& a_previous, std::string& a_error)
		{
			try {
				a_feature.LoadSettings(a_settings);
				return true;
			} catch (const std::exception& e) {
				a_error = fmt::format("{} refused the settings: {}", a_feature.GetShortName(), e.what());
			}
			try {
				a_feature.LoadSettings(a_previous);
			} catch (...) {
				a_error += " (its previous settings could not be put back)";
			}
			return false;
		}

		bool SetSettings(const std::string& a_name, const std::string& a_object, std::string& a_error)
		{
			const auto& list = Feature::GetFeatureList();
			const auto found = std::ranges::find_if(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == a_name; });
			if (found == list.end()) {
				a_error = fmt::format("no feature '{}'", a_name);
				return false;
			}
			const auto patch = json::parse(a_object, nullptr, false);
			if (patch.is_discarded() || !patch.is_object() || patch.empty()) {
				a_error = fmt::format("'{}' is not a JSON object of settings", a_object);
				return false;
			}
			json settings;
			(*found)->SaveSettings(settings);
			if (!settings.is_object()) {
				a_error = fmt::format("{} has no settings object", a_name);
				return false;
			}
			json previous = settings;
			for (const auto& [key, value] : patch.items()) {
				if (!settings.contains(key)) {
					a_error = fmt::format("{} has no setting '{}'", a_name, key);
					return false;
				}
				if (!SameSettingType(settings[key], value)) {
					a_error = fmt::format("{}.{} holds a {}, not a {}", a_name, key, settings[key].type_name(), value.type_name());
					return false;
				}
				settings[key] = value;
			}
			if (!ApplySettings(**found, settings, previous, a_error))
				return false;
			logger::info("[TEST] settings {} = {}", a_name, patch.dump());
			return true;
		}

		bool SetSetting(const std::string& a_arg, std::string& a_error)
		{
			// "<ShortName>.<key>=<JSON value>", one setting written as a menu widget writes it (through the feature's settings JSON).
			// The key may be a path into nested objects and arrays, "PostProcessing.CODBloom.MipBlendFactor[3]=0.2".
			// "<ShortName>={...}" writes several settings at once, as a preset button does: the object is merged into the settings.
			const auto equals = a_arg.find('=');
			if (const auto dot = a_arg.find('.'); equals != std::string::npos && (dot == std::string::npos || dot > equals))
				return SetSettings(a_arg.substr(0, equals), a_arg.substr(equals + 1), a_error);
			const auto dot = a_arg.find('.');
			if (dot == std::string::npos || equals == std::string::npos || equals < dot) {
				a_error = fmt::format("'{}' is not <feature>.<key>=<value> or <feature>={{...}}", a_arg);
				return false;
			}
			const auto name = a_arg.substr(0, dot);
			const auto key = a_arg.substr(dot + 1, equals - dot - 1);
			const auto& list = Feature::GetFeatureList();
			const auto found = std::ranges::find_if(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == name; });
			if (found == list.end()) {
				a_error = fmt::format("no feature '{}'", name);
				return false;
			}
			json settings;
			(*found)->SaveSettings(settings);
			std::string path;
			json* target = nullptr;
			if (settings.is_object() && settings.contains(key)) {
				target = &settings[key];  // the flat form, whatever the key holds
				path = key;
			} else {
				target = FindSettingByKey(settings, key, path);
			}
			if (!target) {
				a_error = fmt::format("{} has no setting '{}'", name, key);
				return false;
			}
			const auto value = json::parse(a_arg.substr(equals + 1), nullptr, false);
			if (value.is_discarded()) {
				a_error = fmt::format("'{}' is not a JSON value", a_arg.substr(equals + 1));
				return false;
			}
			if (!SameSettingType(*target, value)) {
				a_error = fmt::format("{}.{} holds a {}, not a {}", name, path, target->type_name(), value.type_name());
				return false;
			}
			json previous = settings;
			*target = value;
			if (!ApplySettings(**found, settings, previous, a_error))
				return false;
			logger::info("[TEST] setting {}.{} = {}", name, path, value.dump());
			return true;
		}

		void RegisterGeneric()
		{
			RegisterCommand("console", ConsoleCommand);
			RegisterCommand("exit", [](const std::string&, std::string&) {
				RequestExit();
				return true;
			});
			RegisterCommand("shot", Shot);
			RegisterCommand("place", [](const std::string& a_arg, std::string&) {
				LogPlace(a_arg.empty() ? std::string_view("place step") : std::string_view(a_arg));
				return true;
			});
			RegisterCommand("burst", Burst);
			RegisterCommand("flicker-watch", FlickerWatch);
			FlickerScope::RegisterCommands();
			RegisterCommand("loadscreen", ForceLoadScreen);
			RegisterCommand("loadscreens", LoadScreenCycle::Start);
			RegisterCommand("window", Window);
			RegisterCommand("weather", Weather);
			RegisterCommand("feature", SetFeature);
			RegisterCommand("setting", SetSetting);
			// "settings", inside the next ImGui frame as the menu's buttons act: "save" writes the user config as the menu's Save
			// does, "load" reads it back as Restore Saved Settings does, "restore=<ShortName>" is the feature's Restore Defaults,
			// "show=<ShortName>" logs the feature's settings JSON.
			RegisterCommand("settings", [](const std::string& a_arg, std::string& a_error) {
				Feature* feature = nullptr;
				const auto equals = a_arg.find('=');
				const auto verb = a_arg.substr(0, equals);
				if (equals != std::string::npos && (verb == "show" || verb == "restore")) {
					const auto& list = Feature::GetFeatureList();
					const auto found = std::ranges::find_if(list, [name = a_arg.substr(equals + 1)](Feature* a_feature) { return a_feature && a_feature->GetShortName() == name; });
					if (found == list.end()) {
						a_error = fmt::format("no feature '{}'", a_arg.substr(equals + 1));
						return false;
					}
					feature = *found;
				} else if (a_arg != "save" && a_arg != "load") {
					a_error = fmt::format("'{}' is not save, load, restore=<feature> or show=<feature>", a_arg);
					return false;
				}
				Menu::GetSingleton()->PostUiTask([a_arg, verb, feature] {
					if (verb == "show") {
						json settings;
						feature->SaveSettings(settings);
						logger::info("[TEST] settings show {} = {}", feature->GetShortName(), settings.dump());
						return;
					}
					if (verb == "restore")
						globals::state->RestoreFeatureLayers(feature);
					else if (a_arg == "save")
						SaveManager::SaveAll();
					else
						globals::state->Load();
					logger::info("[TEST] settings {}", a_arg);
				});
				return true;
			});
			// "timestep": the game timer's fixed step in milliseconds (BSTimer's clamp, what iFPSClamp sets), 0 for the wall clock. With a
			// fixed step every update advances the same game time, so runs at different render rates reach the same game time per frame.
			RegisterCommand("timestep", [](const std::string& a_arg, std::string& a_error) {
				float ms = 0.0f;
				const auto [end, error] = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), ms);
				auto* timer = RE::BSTimer::GetSingleton();
				if (error != std::errc{} || end != a_arg.data() + a_arg.size() || ms < 0.0f || !timer) {
					a_error = fmt::format("timestep '{}' is not a step in milliseconds (0 for the wall clock)", a_arg);
					return false;
				}
				timer->clamp = ms;
				timer->clampRemainder = 0.0f;
				logger::info("[TEST] timestep: the game timer steps {}", ms > 0.0f ? fmt::format("{} ms an update", ms) : std::string("by the wall clock"));
				return true;
			});
			// "profiler": "on" keeps GPU and CPU pass timing running as the performance overlay does; "dump" logs every pass it holds.
			RegisterCommand("profiler", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg == "on") {
					globals::profiler->KeepActive(1u << 30);
					return true;
				}
				if (a_arg != "dump") {
					a_error = "profiler takes on or dump";
					return false;
				}
				const auto stats = globals::profiler->GetStatistics();
				logger::info("[TEST] profiler: {} passes, {:.3f} ms GPU in the last frame", stats.size(), globals::profiler->GetTotalTimeMs());
				for (const auto& pass : stats)
					logger::info("[TEST] profiler pass '{}': GPU {:.3f} ms (avg {:.3f}), CPU {:.3f} ms, valid {}", pass.name, pass.gpuTimeMs, pass.avgMs, pass.cpuTimeMs, pass.valid);
				return true;
			});
			// "call": <owner>.<name>[=<arg>], a feature's registered test command (RegisterFeatureCommand).
			RegisterCommand("call", [](const std::string& a_arg, std::string& a_error) {
				const auto equals = a_arg.find('=');
				const std::string target = a_arg.substr(0, equals);
				const auto dot = target.find('.');
				if (dot == std::string::npos || dot == 0 || dot + 1 == target.size()) {
					a_error = fmt::format("'{}' is not <owner>.<name>[=<arg>]", a_arg);
					return false;
				}
				const std::string arg = equals == std::string::npos ? std::string{} : a_arg.substr(equals + 1);
				return RunFeatureCommand(std::string_view(target).substr(0, dot), std::string_view(target).substr(dot + 1), arg, a_error);
			});
			RegisterCommand("cast", Cast::Start);
			RegisterCommand("attack", Cast::StartAttack);
			RegisterCommand("move", [](const std::string& a_arg, std::string& a_error) { return ParseMotion(a_arg, moving, a_error); });
			RegisterCommand("turn", [](const std::string& a_arg, std::string& a_error) { return ParseMotion(a_arg, turning, a_error); });
			RegisterCommand("look", StartLook);
			RegisterCommand("mouse", StartMouse);
			RegisterCommand("route", StartRoute);
			RegisterCommand("fly", StartFly);
			RegisterCommand("signal", [](const std::string& a_arg, std::string&) {
				auto& registry = Commands();
				std::scoped_lock lock(registry.mutex);
				registry.signals.insert(a_arg);
				return true;
			});
			RegisterCommand("mark", [](const std::string& a_arg, std::string&) {
				MemProbe::Mark(a_arg, Run().frame);
				StallProbe::Mark(a_arg);
				Simulation::Physics::Mark(a_arg);
				return true;
			});
			RegisterCommand("vram-json", [](const std::string&, std::string&) {
				const auto path = Vram::WriteJson(logger::log_directory().value_or(std::filesystem::path{}));
				logger::info("[TEST] VRAM attribution written to {}", path.string());
				Vram::BlockTrim::LogCensus("vram-json");
				return true;
			});
			// "vram-budget-limit": <MiB>, caps the video memory budget (0 removes the cap) for everything that keeps to the shared target and for
			// ORG's allocator: a budget that falls mid-run, as when another application takes video memory. Above the cap the allocator also
			// places what it can in system memory.
			RegisterCommand("vram-budget-limit", [](const std::string& a_arg, std::string& a_error) {
				std::uint64_t mib = 0;
				const auto parsed = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), mib);
				if (parsed.ec != std::errc{} || parsed.ptr != a_arg.data() + a_arg.size()) {
					a_error = fmt::format("'{}' is not a number of MiB", a_arg);
					return false;
				}
				Vram::BlockTrim::SetTestBudgetLimit(mib);
				return true;
			});
			// "pov": first|third, as the POV key switches it; no console command does.
			RegisterCommand("pov", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "first" && a_arg != "third") {
					a_error = "not first or third";
					return false;
				}
				AddTask([first = a_arg == "first"] {
					if (auto* camera = CS_ENGINE_READ(Camera, Other, RE::PlayerCamera::GetSingleton()))
						first ? camera->ForceFirstPerson() : camera->ForceThirdPerson();
				});
				return true;
			});
			// "campin": 1|0, every render frame drawn from the camera the first pinned frame drew (Snapshot::FrameCamera::Pin), whatever
			// the game camera does. Graph modes only: a frame that still changes while the game camera moves reads the game's camera.
			RegisterCommand("campin", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "1" && a_arg != "0") {
					a_error = "not 1 or 0";
					return false;
				}
				if (!Snapshot::FrameCamera::Owned()) {
					a_error = "the frame camera is the engine's (plain D3D11)";
					return false;
				}
				Snapshot::FrameCamera::Pin(a_arg == "1");
				return true;
			});
			// "refraction": <power>, the player's refraction on with that power through Actor::SetRefraction (vfunc 0xC3), as
			// invisibility sets it; 0 turns it off.
			RegisterCommand("refraction", [](const std::string& a_arg, std::string&) {
				AddTask([power = std::strtof(a_arg.c_str(), nullptr)] {
					if (auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton()))
						player->SetRefraction(power > 0.0f, power);
				});
				return true;
			});
			// "draw": 1|0, the player's weapons or magic hands drawn or sheathed.
			RegisterCommand("draw", [](const std::string& a_arg, std::string&) {
				AddTask([draw = a_arg != "0"] {
					if (auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton()))
						player->DrawWeaponMagicHands(draw);
				});
				return true;
			});
			// "face-npc": <n>[,<distance>[,<side>]], the player placed in front of the n-th nearest actor in its cell, facing it.
			RegisterCommand("face-npc", [](const std::string& a_arg, std::string&) {
				std::size_t index = 0;
				float distance = 110.0f, side = 0.0f;
				std::sscanf(a_arg.c_str(), "%zu,%f,%f", &index, &distance, &side);
				AddTask([index, distance, side] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					const auto [actor, away] = NearestActor(index, [&](RE::Actor& a_actor) { return !a_actor.IsDead() && player && a_actor.GetParentCell() == player->GetParentCell(); });
					if (!actor) {
						logger::info("[TEST] face-npc: no actor at {}", index);
						return;
					}
					const auto position = PlaceInFront(player, actor, distance, side);
					logger::info("[TEST] face-npc: {} ({:08X}) at {} units, player placed at ({:.0f} {:.0f} {:.0f})", actor->GetDisplayFullName(), actor->GetFormID(), away,
						position.x, position.y, position.z);
				});
				return true;
			});
			// "move-npc": <n>,<x>,<y>[,<z>], the n-th nearest actor in the player's cell moved that far at once.
			RegisterCommand("move-npc", [](const std::string& a_arg, std::string& a_error) {
				std::size_t index = 0;
				RE::NiPoint3 by;
				if (std::sscanf(a_arg.c_str(), "%zu,%f,%f,%f", &index, &by.x, &by.y, &by.z) < 3) {
					a_error = fmt::format("'{}' is not <n>,<x>,<y>[,<z>]", a_arg);
					return false;
				}
				AddTask([index, by] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					const auto [actor, away] = NearestActor(index, [&](RE::Actor& a_actor) { return !a_actor.IsDead() && player && a_actor.GetParentCell() == player->GetParentCell(); });
					if (actor)
						actor->SetPosition(actor->GetPosition() + by, true);
					logger::info("[TEST] move-npc: {} at {} units", actor ? actor->GetDisplayFullName() : "no actor", away);
				});
				return true;
			});
			// "graph-var": <base form, hex>,<variable>,<value>: that float variable of the animation graph of every loaded reference of the base
			// form near the player, as Papyrus' SetAnimationVariableFloat sets it.
			RegisterCommand("graph-var", [](const std::string& a_arg, std::string& a_error) {
				RE::FormID base = 0;
				char variable[64]{};
				float value = 0.0f;
				if (std::sscanf(a_arg.c_str(), "%x,%63[^,],%f", &base, variable, &value) != 3) {
					a_error = fmt::format("'{}' is not <base form>,<variable>,<value>", a_arg);
					return false;
				}
				AddTask([base, name = RE::BSFixedString(variable), value] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* tes = CS_ENGINE_READ(Scene, Other, RE::TES::GetSingleton());
					std::uint32_t found = 0, set = 0;
					if (player && tes)
						tes->ForEachReferenceInRange(player, 4096.0f, [&](RE::TESObjectREFR* a_reference) {
							const auto* object = a_reference ? a_reference->GetBaseObject() : nullptr;
							if (object && object->GetFormID() == base) {
								++found;
								set += a_reference->SetGraphVariableFloat(name, value);
							}
							return RE::BSContainer::ForEachResult::kContinue;
						});
					logger::info("[TEST] graph-var: {} of {} references of {:08X} took {} = {}", set, found, base, name.c_str(), value);
				});
				return true;
			});
			// "watch": <n>[,<speedmult>[,<item>]]. The n-th nearest living NPC becomes the stall probe's watched NPC (stall-renders.csv's npc_*
			// columns). A speed multiplier sets its SpeedMult, applied by a carry weight change as the
			// console does (0 leaves it). An item (a form id in hex, such as a torch, 1d4ec) is given to it and equipped.
			RegisterCommand("watch", [](const std::string& a_arg, std::string&) {
				std::size_t index = 0;
				float speed = 0.0f;
				RE::FormID item = 0;
				std::sscanf(a_arg.c_str(), "%zu,%f,%x", &index, &speed, &item);
				AddTask([index, speed, item] {
					const auto [actor, away] = NearestActor(index, [](RE::Actor& a_actor) { return !a_actor.IsDead(); });
					if (!actor) {
						logger::info("[TEST] watch: no actor at {}", index);
						return;
					}
					if (speed > 0.0f) {
						auto* values = actor->AsActorValueOwner();
						values->SetActorValue(RE::ActorValue::kSpeedMult, speed);
						values->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent, RE::ActorValue::kCarryWeight, 1.0f);
					}
					auto* object = item ? RE::TESForm::LookupByID<RE::TESBoundObject>(item) : nullptr;
					if (object) {
						actor->AddObjectToContainer(object, nullptr, 1, nullptr);
						RE::ActorEquipManager::GetSingleton()->EquipObject(actor, object);
					}
					StallProbe::SetWatchedNpc(actor->GetFormID());
					logger::info("[TEST] watch: {} ({:08X}) at {:.0f} units{}{}", actor->GetDisplayFullName(), actor->GetFormID(), away,
						speed > 0.0f ? fmt::format(", speed {:.0f}", speed) : std::string{}, object ? fmt::format(", equipped {:08X}", item) : std::string{});
				});
				return true;
			});
			// "face-female": <n>,<distance>,<side>[,strip], as face-npc among the female actors; strip unequips her worn armor.
			RegisterCommand("face-female", [](const std::string& a_arg, std::string&) {
				std::size_t index = 0;
				float distance = 110.0f, side = 0.0f;
				char flag[16]{};
				std::sscanf(a_arg.c_str(), "%zu,%f,%f,%15s", &index, &distance, &side, flag);
				const bool strip = std::strcmp(flag, "strip") == 0;
				AddTask([index, distance, side, strip] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* actor = NearestActor(index, IsFemale).first;
					if (!player || !actor) {
						logger::info("[TEST] face-female: no female actor at {}", index);
						return;
					}
					std::uint32_t stripped = 0;
					if (strip) {
						auto* equip = RE::ActorEquipManager::GetSingleton();
						for (auto& [object, entry] : actor->GetInventory([](RE::TESBoundObject& a_object) { return a_object.IsArmor(); }))
							if (entry.second && entry.second->IsWorn()) {
								equip->UnequipObject(actor, object);
								++stripped;
							}
					}
					const auto position = PlaceInFront(player, actor, distance, side);
					logger::info("[TEST] face-female: {} ({:08X}), {} armor pieces unequipped, player placed at ({:.0f} {:.0f} {:.0f})", actor->GetDisplayFullName(),
						actor->GetFormID(), stripped, position.x, position.y, position.z);
				});
				return true;
			});
			// "morph-female": <n>,<morph>[,<value>], a RaceMenu body morph on the n-th nearest female actor, through skee's Papyrus functions.
			RegisterCommand("morph-female", [](const std::string& a_arg, std::string& a_error) {
				std::size_t index = 0;
				char morph[64]{};
				float value = 1.0f;
				if (std::sscanf(a_arg.c_str(), "%zu,%63[^,],%f", &index, morph, &value) < 2) {
					a_error = fmt::format("'{}' is not <n>,<morph>[,<value>]", a_arg);
					return false;
				}
				AddTask([index, morphName = std::string(morph), value] {
					auto* actor = NearestActor(index, IsFemale).first;
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					if (!actor || !vm) {
						logger::info("[TEST] morph-female: no female actor at {}", index);
						return;
					}
					RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
					RE::TESObjectREFR* reference = actor;
					const bool set = vm->DispatchStaticCall("NiOverride", "SetBodyMorph",
						RE::MakeFunctionArguments(std::move(reference), RE::BSFixedString(morphName), RE::BSFixedString("DCLFTest"), float(value)), none);
					reference = actor;
					const bool update = vm->DispatchStaticCall("NiOverride", "UpdateModelWeight", RE::MakeFunctionArguments(std::move(reference)), none);
					logger::info("[TEST] morph-female: {} ({:08X}) {} = {}: SetBodyMorph {}, UpdateModelWeight {}", actor->GetDisplayFullName(), actor->GetFormID(), morphName,
						value, set ? "queued" : "not found", update ? "queued" : "not found");
				});
				return true;
			});
			// "equip": <plugin>|<local id>[|off], a plugin's item given to the player and equipped, or unequipped with off. The form is
			// looked up by its plugin's name and its id inside it (hex), so a run needs no load order index.
			RegisterCommand("equip", [](const std::string& a_arg, std::string& a_error) {
				const auto bar = a_arg.find('|');
				if (bar == std::string::npos) {
					a_error = fmt::format("'{}' is not <plugin>|<local id>[|off]", a_arg);
					return false;
				}
				const auto rest = a_arg.substr(bar + 1);
				const auto bar2 = rest.find('|');
				AddTask([plugin = a_arg.substr(0, bar), id = static_cast<RE::FormID>(std::strtoul(rest.c_str(), nullptr, 16)),
							off = bar2 != std::string::npos && rest.substr(bar2 + 1) == "off"] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* handler = RE::TESDataHandler::GetSingleton();
					const auto* file = handler ? handler->LookupModByName(plugin) : nullptr;
					// A light plugin's forms are FE, its light index, then the low 12 bits of the local id.
					const RE::FormID formId = !file                      ? 0 :
					                          file->compileIndex == 0xFE ? (0xFE000000u | (RE::FormID(file->smallFileCompileIndex) << 12) | (id & 0xFFFu)) :
					                                                       ((RE::FormID(file->compileIndex) << 24) | (id & 0xFFFFFFu));
					auto* object = formId ? RE::TESForm::LookupByID<RE::TESBoundObject>(formId) : nullptr;
					if (!player || !object) {
						logger::info("[TEST] equip: no item {:X} in {} ({})", id, plugin, file ? fmt::format("no bound object {:08X}", formId) : std::string("not loaded"));
						return;
					}
					auto* equip = RE::ActorEquipManager::GetSingleton();
					if (off) {
						equip->UnequipObject(player, object);
					} else {
						if (player->GetItemCount(object) == 0)
							player->AddObjectToContainer(object, nullptr, 1, nullptr);
						equip->EquipObject(player, object);
					}
					logger::info("[TEST] equip: {} {:08X} ({} {:X})", off ? "unequipped" : "equipped", object->GetFormID(), plugin, id);
				});
				return true;
			});
			// "head-part": <plugin>|<local id>, a head part such as a hair put on the player, as RaceMenu does: the base's part of that type is
			// replaced and the player's 3D is made again. The form is looked up as for "equip".
			RegisterCommand("head-part", [](const std::string& a_arg, std::string& a_error) {
				const auto bar = a_arg.find('|');
				if (bar == std::string::npos) {
					a_error = fmt::format("'{}' is not <plugin>|<local id>", a_arg);
					return false;
				}
				AddTask([plugin = a_arg.substr(0, bar), id = static_cast<RE::FormID>(std::strtoul(a_arg.c_str() + bar + 1, nullptr, 16))] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* base = player ? player->GetActorBase() : nullptr;
					auto* handler = RE::TESDataHandler::GetSingleton();
					auto* part = handler ? handler->LookupForm<RE::BGSHeadPart>(id, plugin) : nullptr;
					if (!base || !part) {
						logger::info("[TEST] head-part: no head part {:X} in {}", id, plugin);
						return;
					}
					base->ChangeHeadPart(part);
					player->DoReset3D(true);
					logger::info("[TEST] head-part: {} ({:08X})", part->GetFormEditorID(), part->GetFormID());
				});
				return true;
			});
			// "morph-player": <morph>[,<value>], a RaceMenu body morph on the player, through skee's Papyrus functions, as morph-female.
			RegisterCommand("morph-player", [](const std::string& a_arg, std::string& a_error) {
				char morph[64]{};
				float value = 1.0f;
				if (std::sscanf(a_arg.c_str(), "%63[^,],%f", morph, &value) < 1) {
					a_error = fmt::format("'{}' is not <morph>[,<value>]", a_arg);
					return false;
				}
				AddTask([morphName = std::string(morph), value] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					if (!player || !vm)
						return;
					RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
					RE::TESObjectREFR* reference = player;
					const bool set = vm->DispatchStaticCall("NiOverride", "SetBodyMorph",
						RE::MakeFunctionArguments(std::move(reference), RE::BSFixedString(morphName), RE::BSFixedString("DCLFTest"), float(value)), none);
					reference = player;
					const bool update = vm->DispatchStaticCall("NiOverride", "UpdateModelWeight", RE::MakeFunctionArguments(std::move(reference)), none);
					logger::info("[TEST] morph-player: {} = {}: SetBodyMorph {}, UpdateModelWeight {}", morphName, value, set ? "queued" : "not found",
						update ? "queued" : "not found");
				});
				return true;
			});
			// "setter-store-player": the player's skin shapes given a face material as DCMF's skin sets give one a tint map: a new FaceGen
			// material through SetMaterial, its subsurface and detail maps stored straight into it, the face flags through SetFlags, then
			// its tint map stored straight into it with no setter after. The skin's diffuse map stands in for the tint and detail maps.
			RegisterCommand("setter-store-player", [](const std::string&, std::string&) {
				AddTask([] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* root = player ? player->Get3D(false) : nullptr;
					if (!root)
						return;
					using Feature = RE::BSShaderMaterial::Feature;
					using Flag8 = RE::BSShaderProperty::EShaderPropertyFlag8;
					std::uint32_t changed = 0;
					RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
						auto* shader = netimmerse_cast<RE::BSLightingShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get());
						auto* from = shader ? static_cast<RE::BSLightingShaderMaterialBase*>(shader->material) : nullptr;
						if (!from || from->GetFeature() != Feature::kFaceGenRGBTint || !from->diffuseTexture)
							return RE::BSVisit::BSVisitControl::kContinue;
						const auto diffuse = from->diffuseTexture;
						const auto subsurface = from->rimSoftLightingTexture;
						auto* made = RE::BSLightingShaderMaterialBase::CreateMaterial(Feature::kFaceGen);
						if (!made)
							return RE::BSVisit::BSVisitControl::kContinue;
						made->CopyBaseMembers(from);
						shader->SetMaterial(made, true);
						// CreateMaterial takes it from the thread's scrap heap; SetMaterial kept a copy.
						made->~BSLightingShaderMaterialBase();
						RE::MemoryManager::GetSingleton()->GetThreadScrapHeap()->Deallocate(made);
						auto* face = static_cast<RE::BSLightingShaderMaterialFacegen*>(shader->material);
						face->subsurfaceTexture = subsurface;
						face->detailTexture = diffuse;
						shader->SetFlags(Flag8::kFaceGenRGBTint, false);
						shader->SetFlags(Flag8::kFace, true);
						face->tintTexture = diffuse;
						++changed;
						return RE::BSVisit::BSVisitControl::kContinue;
					});
					logger::info("[TEST] setter-store-player: {} skin shapes given a face material", changed);
				});
				return true;
			});
			// "player-tint": hair=<rrggbb>, skin=<aarrggbb> or update. The colours as RaceMenu's sliders set them (racemenu.psc): hair through
			// its own colour form and Game.UpdateHairColor, skin through the skin tone mask (type 6) and Game.UpdateTintMaskColors. "update" is
			// what it does after a preset load: both calls, then the player's 3D is made again.
			RegisterCommand("player-tint", [](const std::string& a_arg, std::string& a_error) {
				const bool hair = a_arg.starts_with("hair="), skin = a_arg.starts_with("skin=");
				if (!hair && !skin && a_arg != "update") {
					a_error = fmt::format("'{}' is not hair=<rrggbb>, skin=<aarrggbb> or update", a_arg);
					return false;
				}
				const auto argb = hair || skin ? static_cast<std::uint32_t>(std::strtoul(a_arg.c_str() + 5, nullptr, 16)) : 0u;
				AddTask([hair, skin, argb] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* base = player ? player->GetActorBase() : nullptr;
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					if (!base || !vm)
						return;
					RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
					if (hair) {
						auto* handler = RE::TESDataHandler::GetSingleton();
						auto* form = handler ? handler->LookupForm<RE::BGSColorForm>(0x801, "RaceMenu.esp") : nullptr;
						if (!form) {
							logger::info("[TEST] player-tint: no colour form 801 in RaceMenu.esp");
							return;
						}
						form->color = RE::Color(static_cast<std::uint8_t>(argb >> 16), static_cast<std::uint8_t>(argb >> 8), static_cast<std::uint8_t>(argb), 0);
						base->SetHairColor(form);
					} else if (skin) {
						vm->DispatchStaticCall("Game", "SetTintMaskColor", RE::MakeFunctionArguments(static_cast<std::int32_t>(argb), std::int32_t(6), std::int32_t(0)), none);
					}
					if (!skin)
						vm->DispatchStaticCall("Game", "UpdateHairColor", RE::MakeFunctionArguments(), none);
					if (!hair)
						vm->DispatchStaticCall("Game", "UpdateTintMaskColors", RE::MakeFunctionArguments(), none);
					if (!hair && !skin)
						player->DoReset3D(true);
					logger::info("[TEST] player-tint: {} {:08X}", hair ? "hair" : skin ? "skin" : "update", argb);
				});
				return true;
			});
			// "overlay-player": <node>,<texture>[,<alpha>], a RaceMenu overlay painted on the player through skee's node overrides: the
			// diffuse (key 9, index 0), white tint (key 7) and alpha (key 8) of an overlay shape such as "Body [Ovl0]", as the menu sets them.
			RegisterCommand("overlay-player", [](const std::string& a_arg, std::string& a_error) {
				char node[64]{};
				char texture[260]{};
				float alpha = 1.0f;
				if (std::sscanf(a_arg.c_str(), "%63[^,],%259[^,],%f", node, texture, &alpha) < 2) {
					a_error = fmt::format("'{}' is not <node>,<texture>[,<alpha>]", a_arg);
					return false;
				}
				AddTask([nodeName = std::string(node), texturePath = std::string(texture), alpha] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					auto* base = player ? player->GetActorBase() : nullptr;
					if (!player || !vm || !base)
						return;
					const bool female = base->GetSex() == RE::SEX::kFemale;
					RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
					RE::TESObjectREFR* reference = player;
					const bool tex = vm->DispatchStaticCall("NiOverride", "AddNodeOverrideString",
						RE::MakeFunctionArguments(std::move(reference), bool(female), RE::BSFixedString(nodeName), std::int32_t(9), std::int32_t(0),
							RE::BSFixedString(texturePath), true),
						none);
					reference = player;
					vm->DispatchStaticCall("NiOverride", "AddNodeOverrideInt",
						RE::MakeFunctionArguments(std::move(reference), bool(female), RE::BSFixedString(nodeName), std::int32_t(7), std::int32_t(-1), std::int32_t(0xFFFFFF), true),
						none);
					reference = player;
					vm->DispatchStaticCall("NiOverride", "AddNodeOverrideFloat",
						RE::MakeFunctionArguments(std::move(reference), bool(female), RE::BSFixedString(nodeName), std::int32_t(8), std::int32_t(-1), float(alpha), true),
						none);
					logger::info("[TEST] overlay-player: {} = {} (alpha {}): AddNodeOverrideString {}", nodeName, texturePath, alpha, tex ? "queued" : "not found");
				});
				return true;
			});
			// "npc-alpha": <n>,<alpha>, Actor::SetAlpha on the n-th nearest actor in the player's cell.
			RegisterCommand("npc-alpha", [](const std::string& a_arg, std::string&) {
				const auto index = static_cast<std::size_t>(std::strtoul(a_arg.c_str(), nullptr, 10));
				const auto comma = a_arg.find(',');
				const float alpha = comma == std::string::npos ? 1.0f : std::strtof(a_arg.c_str() + comma + 1, nullptr);
				AddTask([index, alpha] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* actor = NearestActor(index, [&](RE::Actor& a_actor) { return player && a_actor.GetParentCell() == player->GetParentCell(); }).first;
					if (actor) {
						actor->SetAlpha(alpha);
						logger::info("[TEST] npc-alpha: {} ({:08X}) set to {}", actor->GetDisplayFullName(), actor->GetFormID(), alpha);
					}
				});
				return true;
			});
			// "shot-ui": a capture as the menu's button takes it, of the next frame's clean scene, into the user's screenshot folder.
			RegisterCommand("shot-ui", [](const std::string&, std::string&) {
				globals::features::screenshotFeature.captureRequested = true;
				return true;
			});
			// "cs-menu": open|close, Community Shaders' own menu. font=<px> sets a fixed font size (a font reload) and font=saved puts the
			// saved size back, so closing the menu saves the user's settings unchanged. Each acts at the next ImGui frame's start, as
			// the menu's own input does.
			RegisterCommand("cs-menu", [](const std::string& a_arg, std::string& a_error) {
				static std::optional<std::pair<bool, float>> savedFont;
				auto* menu = Menu::GetSingleton();
				if (a_arg == "open" || a_arg == "close") {
					menu->RequestOpen(a_arg == "open");
				} else if (a_arg == "font=saved") {
					menu->PostUiTask([menu] {
						if (savedFont)
							std::tie(menu->GetSettings().UseResolutionFont, menu->GetSettings().Theme.FontSize) = *std::exchange(savedFont, std::nullopt);
					});
				} else if (a_arg.starts_with("font=")) {
					menu->PostUiTask([menu, size = std::strtof(a_arg.c_str() + 5, nullptr)] {
						auto& settings = menu->GetSettings();
						if (!savedFont)
							savedFont = std::pair{ settings.UseResolutionFont, settings.Theme.FontSize };
						settings.UseResolutionFont = false;
						settings.Theme.FontSize = size;
					});
				} else {
					a_error = "cs-menu takes open, close, font=<px> or font=saved";
					return false;
				}
				return true;
			});
			// "cs-editor": open|close, the CS Editor with its viewport window shown. It acts in the next ImGui frame, as the hotkey does.
			RegisterCommand("cs-editor", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "open" && a_arg != "close") {
					a_error = "cs-editor takes open or close";
					return false;
				}
				Menu::GetSingleton()->PostUiTask([open = a_arg == "open"] {
					auto* editor = EditorWindow::GetSingleton();
					if (open)
						editor->settings.showViewport = true;
					if (editor->open != open)
						globals::features::csEditor.ToggleEditorWindow();
					if (editor->open != open)
						logger::error("[TEST] cs-editor: the editor did not {}", open ? "open" : "close");
				});
				return true;
			});
			// "cs-ui": an action taken as the CS menu's and editor's widgets take it, inside the next ImGui frame, so its engine writes
			// go through the game-thread queue: setting <ShortName>.<key>=<JSON>, hour=<h>, timescale=<x>, pause, resume,
			// lock=<weather editor id or hex form id>, unlock. Check the result with "cs-ui-expect" a few frames later.
			RegisterCommand("cs-ui", [](const std::string& a_arg, std::string& a_error) {
				auto* menu = Menu::GetSingleton();
				auto* editor = EditorWindow::GetSingleton();
				float value = 0.0f;
				if (a_arg.starts_with("setting ")) {
					menu->PostUiTask([line = a_arg.substr(8)] {
						std::string error;
						if (!SetSetting(line, error))
							logger::error("[TEST] cs-ui setting {}: {}", line, error);
					});
				} else if (std::sscanf(a_arg.c_str(), "hour=%f", &value) == 1) {
					menu->PostUiTask([editor, value] { editor->SetGameHour(value); });
				} else if (std::sscanf(a_arg.c_str(), "timescale=%f", &value) == 1) {
					menu->PostUiTask([editor, value] { editor->SetTimeScale(value); });
				} else if (a_arg == "pause" || a_arg == "resume") {
					menu->PostUiTask([editor, pause = a_arg == "pause"] { pause ? editor->PauseTime() : editor->ResumeTime(); });
				} else if (a_arg.starts_with("lock=")) {
					auto* weather = FindWeather(a_arg.substr(5), a_error);
					if (!weather)
						return false;
					menu->PostUiTask([editor, weather] { editor->LockWeatherForUser(weather); });
				} else if (a_arg == "unlock") {
					menu->PostUiTask([editor] { editor->ReleaseUserWeatherLock(); });
				} else {
					a_error = "cs-ui takes setting <ShortName>.<key>=<JSON>, hour=<h>, timescale=<x>, pause, resume, lock=<weather> or unlock";
					return false;
				}
				logger::info("[TEST] cs-ui {}: queued for the ImGui frame", a_arg);
				return true;
			});
			// "cs-ui-expect": fails unless the game state is as a "cs-ui" action left it: hour=<h> (within 0.05), timescale=<x>,
			// paused, running, lock=<weather>, unlocked, setting <ShortName>.<key>=<JSON> (the feature's saved value), ui-writes=0
			// (no engine write from the ImGui frame went around the game-thread queue).
			RegisterCommand("cs-ui-expect", [](const std::string& a_arg, std::string& a_error) {
				auto* editor = EditorWindow::GetSingleton();
				auto calendar = Util::Climate::GetCalendar();
				auto* sky = CS_ENGINE_READ(Sky, Other, globals::game::sky);
				float value = 0.0f;
				std::string seen;
				bool holds = false;
				if (std::sscanf(a_arg.c_str(), "hour=%f", &value) == 1) {
					const float hour = calendar && calendar->gameHour ? calendar->gameHour->value : -1.0f;
					holds = std::abs(hour - value) < 0.05f;
					seen = fmt::format("the game hour is {:.3f}", hour);
				} else if (std::sscanf(a_arg.c_str(), "timescale=%f", &value) == 1) {
					const float scale = calendar && calendar->timeScale ? calendar->timeScale->value : -1.0f;
					holds = std::abs(scale - value) < 0.001f;
					seen = fmt::format("the timescale is {:.3f}", scale);
				} else if (a_arg == "paused" || a_arg == "running") {
					const float scale = calendar && calendar->timeScale ? calendar->timeScale->value : -1.0f;
					holds = (a_arg == "paused") == (editor->IsTimePaused() && scale == 0.0f);
					seen = fmt::format("time is {} with timescale {:.3f}", editor->IsTimePaused() ? "paused" : "running", scale);
				} else if (a_arg.starts_with("lock=")) {
					auto* weather = FindWeather(a_arg.substr(5), a_error);
					if (!weather)
						return false;
					auto* locked = editor->GetLockedWeather();
					holds = editor->IsWeatherLockedByUser(weather) && sky && sky->currentWeather == weather;
					seen = fmt::format("the lock holds {:08X}, the sky shows {:08X}", locked ? locked->GetFormID() : 0, sky && sky->currentWeather ? sky->currentWeather->GetFormID() : 0);
				} else if (a_arg == "unlocked") {
					holds = !editor->IsWeatherLocked();
					seen = holds ? "no lock" : "a weather is locked";
				} else if (a_arg.starts_with("setting ")) {
					const auto line = a_arg.substr(8);
					const auto dot = line.find('.');
					const auto equals = line.find('=');
					const auto& list = Feature::GetFeatureList();
					const auto found = dot == std::string::npos || equals == std::string::npos || equals < dot ?
					                       list.end() :
					                       std::ranges::find_if(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == line.substr(0, dot); });
					if (found == list.end()) {
						a_error = fmt::format("'{}' is not setting <ShortName>.<key>=<JSON> of a loaded feature", a_arg);
						return false;
					}
					json settings;
					(*found)->SaveSettings(settings);
					std::string path;
					const json* current = FindSettingByKey(settings, line.substr(dot + 1, equals - dot - 1), path);
					const auto expected = json::parse(line.substr(equals + 1), nullptr, false);
					holds = current && !expected.is_discarded() && *current == expected;
					seen = current ? fmt::format("{} is {}", path, current->dump()) : std::string("no such setting");
				} else if (a_arg == "ui-writes=0") {
					const auto missed = GameThread::UnsafeWrites();
					holds = missed == 0;
					seen = fmt::format("{} engine writes from the ImGui frame or the render side went around GameThread::Write", missed);
				} else {
					a_error = "cs-ui-expect takes hour=<h>, timescale=<x>, paused, running, lock=<weather>, unlocked, setting <ShortName>.<key>=<JSON> or ui-writes=0";
					return false;
				}
				logger::info("[TEST] cs-ui-expect {}: {} ({})", a_arg, holds ? "holds" : "does not hold", seen);
				if (!holds)
					a_error = fmt::format("cs-ui-expect {}: {}", a_arg, seen);
				return holds;
			});
			// "input-state": <label>, logs what decides who gets the player's input: the camera's state, position and forward
			// direction, the input context stack (13 is the free camera's), the menus open, and how many of PlayerControls' handlers take events. For plugins that change them.
			RegisterCommand("input-state", [](const std::string& a_arg, std::string&) {
				AddTask([label = a_arg] {
					auto* camera = CS_ENGINE_READ(Camera, Other, RE::PlayerCamera::GetSingleton());
					const auto* map = RE::ControlMap::GetSingleton();
					const auto* ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton());
					const auto* controls = RE::PlayerControls::GetSingleton();
					if (!camera || !camera->currentState || !map || !ui || !controls)
						return;
					std::string contexts;
					for (const auto context : map->GetRuntimeData().contextPriorityStack)
						contexts += fmt::format("{}{}", contexts.empty() ? "" : " ", static_cast<int>(context));
					std::size_t enabled = 0;
					for (const auto* handler : controls->handlers)
						enabled += handler && handler->inputEventHandlingEnabled;
					const auto at = camera->cameraRoot ? camera->cameraRoot->world.translate : RE::NiPoint3{};
					const auto facing = camera->cameraRoot ? camera->cameraRoot->world.rotate * RE::NiPoint3{ 0.0f, 1.0f, 0.0f } : RE::NiPoint3{};
					logger::info("[TEST] input-state {}: camera state {}, at {:.1f} {:.1f} {:.1f} facing {:.3f} {:.3f} {:.3f}; contexts [{}]; {} menus, {} pausing; {} of {} player handlers enabled, player input {}",
						label, static_cast<int>(camera->currentState->id), at.x, at.y, at.z, facing.x, facing.y, facing.z, contexts, ui->menuStack.size(), ui->numPausesGame, enabled,
						controls->handlers.size(), controls->GetRuntimeData().blockPlayerInput ? "blocked" : "free");
				});
				return true;
			});
			// "menu": <menu name>=show|hide, through the UI message queue ("Journal Menu" is the one Escape opens).
			RegisterCommand("menu", [](const std::string& a_arg, std::string& a_error) {
				const auto equals = a_arg.rfind('=');
				auto* queue = RE::UIMessageQueue::GetSingleton();
				if (equals == std::string::npos || !queue) {
					a_error = fmt::format("'{}' is not <menu name>=show|hide", a_arg);
					return false;
				}
				queue->AddMessage(RE::BSFixedString(a_arg.substr(0, equals)), a_arg.substr(equals + 1) == "show" ? RE::UI_MESSAGE_TYPE::kShow : RE::UI_MESSAGE_TYPE::kHide, nullptr);
				return true;
			});
			// "msgbox": <button index>, pressed on the open message box as its movie presses it (the menu's buttonPress callback), so the
			// box's own callback runs and the box closes. For prompts a run cannot answer with keys, such as a save's missing content.
			RegisterCommand("msgbox", [](const std::string& a_arg, std::string& a_error) {
				int button = -1;
				if (std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), button).ec != std::errc{} || button < 0) {
					a_error = fmt::format("'{}' is not a button index", a_arg);
					return false;
				}
				AddTask([button] {
					auto* ui = RE::UI::GetSingleton();
					auto menu = ui ? ui->GetMenu<RE::MessageBoxMenu>() : nullptr;
					if (!menu || !menu->uiMovie) {
						logger::warn("[TEST] msgbox: no message box is open");
						return;
					}
					struct Find : RE::FxDelegateHandler::CallbackProcessor
					{
						RE::FxDelegateHandler::CallbackFn* press = nullptr;
						void Process(const RE::GString& a_name, RE::FxDelegateHandler::CallbackFn* a_method) override
						{
							if (std::string_view(a_name.c_str()) == "buttonPress")
								press = a_method;
						}
					} find;
					menu->Accept(&find);
					if (!find.press) {
						logger::warn("[TEST] msgbox: the message box has no buttonPress callback");
						return;
					}
					const RE::GFxValue index(static_cast<double>(button));
					find.press(RE::FxDelegateArgs(RE::GFxValue(), menu.get(), menu->uiMovie.get(), &index, 1));
					logger::info("[TEST] msgbox: button {} pressed", button);
				});
				return true;
			});
			// "lockpick": the nearest door or container within 4096 units of the player gets a novice lock, the player a lockpick, and the
			// player activates it, so the lockpicking menu opens with its 3D lock (UI3DSceneManager's scheme 7).
			RegisterCommand("lockpick", [](const std::string&, std::string&) {
				AddTask([] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
					if (!player || !tes)
						return;
					RE::TESObjectREFR* nearest = nullptr;
					float best = 0.0f;
					tes->ForEachReferenceInRange(player, 4096.0f, [&](RE::TESObjectREFR* a_ref) {
						const auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
						if (base && (base->Is(RE::FormType::Door) || base->Is(RE::FormType::Container)) && !a_ref->IsDisabled()) {
							const float distance = a_ref->GetPosition().GetSquaredDistance(player->GetPosition());
							if (!nearest || distance < best) {
								nearest = a_ref;
								best = distance;
							}
						}
						return RE::BSContainer::ForEachResult::kContinue;
					});
					auto* lock = nearest ? (nearest->GetLock() ? nearest->GetLock() : nearest->AddLock()) : nullptr;
					if (!lock) {
						logger::warn("[TEST] lockpick: no door or container near the player to lock");
						return;
					}
					lock->baseLevel = 1;
					lock->key = nullptr;
					lock->SetLocked(true);
					if (auto* pick = RE::TESForm::LookupByID<RE::TESBoundObject>(0x0000000A))
						player->AddObjectToContainer(pick, nullptr, 1, nullptr);
					nearest->ActivateRef(player, 0, nullptr, 0, false);
					logger::info("[TEST] lockpick: {:08X} ({}) locked and activated", nearest->GetFormID(), nearest->GetName());
				});
				return true;
			});
			// "talk": [<n>], the player activates the n-th nearest living, non-hostile, unique person (ActorTypeNPC; generic ones often have no
			// dialogue) among the high actors, as pressing Activate
			// on it does, so its dialogue opens (the Dialogue Menu) when it has any. The player is moved beside it first.
			RegisterCommand("talk", [](const std::string& a_arg, std::string&) {
				const auto index = static_cast<std::size_t>(std::strtoul(a_arg.c_str(), nullptr, 10));
				AddTask([index] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					const auto [actor, away] = NearestActor(index, [&](RE::Actor& a_actor) {
						const auto* race = a_actor.GetRace();
						const auto* base = a_actor.GetActorBase();
						return player && race && race->HasKeywordString("ActorTypeNPC") && base && base->IsUnique() && !a_actor.IsDead() && !a_actor.IsHostileToActor(player) && a_actor.Get3D();
					});
					if (!actor) {
						logger::warn("[TEST] talk: no living, non-hostile, unique person at {} among the high actors", index);
						return;
					}
					// Activation starts a dialogue only within talking range, so the player is moved beside the actor first. The move is
					// queued (PlayerCharacter::ProcessQueuedMove at the next update's start); the activation follows at the next main tick.
					if (away > 150.0f)
						player->MoveTo(actor);
					AddTask([handle = actor->GetHandle(), away] {
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						const auto actor = handle.get();
						if (!actor || !player)
							return;
						actor->ActivateRef(player, 0, nullptr, 0, false);
						logger::info("[TEST] talk: {} ({:08X}) activated, {:.0f} units away before the move", actor->GetDisplayFullName(), actor->GetFormID(), away);
					});
				});
				return true;
			});
			// "fasttravel": [<name>], Game.FastTravel to the persistent map marker of the player's worldspace whose name contains <name>
			// (case-insensitive), or the farthest one without a name: the map's own path, with its fade, travel time and loading screen.
			RegisterCommand("fasttravel", [](const std::string& a_arg, std::string&) {
				AddTask([name = a_arg] {
					auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
					auto* world = player ? player->GetWorldspace() : nullptr;
					auto* persistent = world ? world->persistentCell : nullptr;
					auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
					if (!persistent || !vm) {
						logger::warn("[TEST] fasttravel: the player is not in a worldspace with persistent references");
						return;
					}
					const auto lower = [](std::string a_text) {
						std::ranges::transform(a_text, a_text.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
						return a_text;
					};
					const auto wanted = lower(name);
					RE::TESObjectREFR* target = nullptr;
					std::string targetName;
					float best = -1.0f;
					persistent->ForEachReference([&](RE::TESObjectREFR* a_ref) {
						const auto* marker = a_ref ? a_ref->extraList.GetByType<RE::ExtraMapMarker>() : nullptr;
						const auto* data = marker ? marker->mapData : nullptr;
						if (!data)
							return RE::BSContainer::ForEachResult::kContinue;
						const std::string label = data->locationName.fullName.c_str() ? data->locationName.fullName.c_str() : "";
						const float distance = a_ref->GetPosition().GetDistance(player->GetPosition());
						const bool match = wanted.empty() ? distance > best : lower(label).find(wanted) != std::string::npos;
						if (match) {
							target = a_ref;
							targetName = label;
							best = distance;
							if (!wanted.empty())
								return RE::BSContainer::ForEachResult::kStop;
						}
						return RE::BSContainer::ForEachResult::kContinue;
					});
					if (!target) {
						logger::warn("[TEST] fasttravel: no map marker matching '{}'", name);
						return;
					}
					RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
					RE::TESObjectREFR* destination = target;
					const bool queued = vm->DispatchStaticCall("Game", "FastTravel", RE::MakeFunctionArguments(std::move(destination)), none);
					logger::info("[TEST] fasttravel: to {} ({:08X}), {:.0f} units away: {}", targetName, target->GetFormID(), best, queued ? "queued" : "not found");
				});
				return true;
			});
			// "book": [<form id, hex>], a book opened in the book menu as reading it from the inventory does; without an id, the first
			// book that teaches nothing, is no note and has a book model (a Clutter\Books file named for a book), so it opens with two pages.
			RegisterCommand("book", [](const std::string& a_arg, std::string&) {
				static constexpr auto IsBookModel = [](const char* a_model) {
					std::string model = a_model ? a_model : "";
					std::ranges::transform(model, model.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
					// Notes and recipes keep their models under Clutter\Books too, so the file name decides.
					const auto name = model.substr(model.find_last_of("\\/") + 1);
					return model.find("books\\") != std::string::npos && name.find("book") != std::string::npos && name.find("note") == std::string::npos;
				};
				const auto id = a_arg.empty() ? 0u : static_cast<RE::FormID>(std::strtoul(a_arg.c_str(), nullptr, 16));
				AddTask([id] {
					RE::TESObjectBOOK* book = id ? RE::TESForm::LookupByID<RE::TESObjectBOOK>(id) : nullptr;
					if (!id)
						if (auto* data = CS_ENGINE_READ(Data, Other, RE::TESDataHandler::GetSingleton()))
							for (auto* candidate : data->GetFormArray<RE::TESObjectBOOK>())
								if (candidate && !candidate->TeachesSpell() && !candidate->TeachesSkill() && !candidate->IsNoteScroll() &&
									IsBookModel(candidate->GetModel())) {
									book = candidate;
									break;
								}
					if (!book) {
						logger::warn("[TEST] book: no book {:08X}", id);
						return;
					}
					RE::BookMenu::OpenMenuFromBaseForm(book);
					logger::info("[TEST] book: {:08X} ({}) opened", book->GetFormID(), book->GetName());
				});
				return true;
			});
			// "page": next|prev, the book menu's page turn: the NextPage or PrevPage user event BookMenu::ProcessMessage turns a page for.
			RegisterCommand("page", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "next" && a_arg != "prev") {
					a_error = fmt::format("'{}' is not next or prev", a_arg);
					return false;
				}
				AddTask([next = a_arg == "next"] {
					RE::BSUIMessageData::SendUIStringMessage(RE::BookMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kUserEvent, next ? "NextPage" : "PrevPage");
					logger::info("[TEST] page: {} sent to the book menu", next ? "NextPage" : "PrevPage");
				});
				return true;
			});
			// "activate": <reference form id, hex>, as the player activates it: a plant is harvested, a door opened.
			RegisterCommand("activate", [](const std::string& a_arg, std::string& a_error) {
				std::uint32_t id = 0;
				const auto parsed = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), id, 16);
				if (parsed.ec != std::errc{} || parsed.ptr != a_arg.data() + a_arg.size()) {
					a_error = fmt::format("'{}' is not a hex form id", a_arg);
					return false;
				}
				AddTask([id] {
					auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
					const bool done = reference && reference->ActivateRef(RE::PlayerCharacter::GetSingleton(), 0, nullptr, 0, false);
					logger::info("[TEST] activate: {:08X} {}", id, !reference ? "not found" : done ? "activated" : "refused");
				});
				return true;
			});
			// "uievent": <menu>=<user event>, a user event sent to an open menu, as its input would: MapMenu=LocalMap shows or hides the
			// local map (MapMenu::ProcessMessage, AE 0x140984a80).
			RegisterCommand("uievent", [](const std::string& a_arg, std::string& a_error) {
				const auto split = a_arg.find('=');
				if (split == std::string::npos || split == 0 || split + 1 == a_arg.size()) {
					a_error = fmt::format("'{}' is not <menu>=<user event>", a_arg);
					return false;
				}
				AddTask([menu = a_arg.substr(0, split), userEvent = a_arg.substr(split + 1)] {
					RE::BSUIMessageData::SendUIStringMessage(menu.c_str(), RE::UI_MESSAGE_TYPE::kUserEvent, userEvent.c_str());
					logger::info("[TEST] uievent: {} sent to {}", userEvent, menu);
				});
				return true;
			});
			// "key": <menu user event>, a key press queued as the keyboard's: Right, Left, Up, Down or Accept. Menus act on the user event,
			// so this moves an open menu's selection (the inventory's item list, for its 3D item). Only the press is sent.
			RegisterCommand("key", [](const std::string& a_arg, std::string& a_error) {
				static constexpr std::array<std::pair<std::string_view, std::uint32_t>, 5> kKeys{ { { "Right", 0xCD }, { "Left", 0xCB }, { "Up", 0xC8 },
					{ "Down", 0xD0 }, { "Accept", 0x1C } } };
				const auto key = std::ranges::find(kKeys, std::string_view(a_arg), &std::pair<std::string_view, std::uint32_t>::first);
				if (key == kKeys.end()) {
					a_error = fmt::format("'{}' is not Right, Left, Up, Down or Accept", a_arg);
					return false;
				}
				// Sent as "cast" sends its buttons, on the main thread. The input queue's own events are not used: its cached event
				// layout does not match this runtime (AddButtonEvent crashed in 69192).
				AddTask([userEvent = std::string(a_arg), code = key->second] {
					auto* devices = RE::BSInputDeviceManager::GetSingleton();
					if (!devices)
						return;
					// Left to the heap, as "cast" leaves its events.
					RE::InputEvent* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kKeyboard, RE::BSFixedString(userEvent.c_str()), code, 1.0f, 0.0f);
					if (event)
						devices->SendEvent(&event);
				});
				return true;
			});
			// "dikey": <DirectInput scan code>[,up], a keyboard press (or with ",up" its release) sent through the input dispatch call in
			// BSInputDeviceManager::PollInputDevices (SE 67315 / AE 68617 +0x7B). Plugins that read their keys there (ImGui menus such as
			// Open Animation Replacer, PGLite and dMenu, and CS's own hook) see it, which "key" does not reach. The call is made through
			// whatever the call site holds now, so every hook on it runs once more this frame.
			// With ",mapped" the event carries the key's gameplay user event from the control map, so the engine's own handlers
			// (movement, sprint) act on it as on a held key, sent again every input poll until ",up"; ",once" sends the press alone.
			// Without it only plugins that read scan codes see the key.
			RegisterCommand("dikey", [](const std::string& a_arg, std::string& a_error) {
				unsigned code = 0;
				bool release = false, mapped = false, once = false, flagsGood = true;
				const int read = std::sscanf(a_arg.c_str(), "%u", &code);
				for (std::size_t comma = a_arg.find(','); comma != std::string::npos;) {
					const std::size_t next = a_arg.find(',', comma + 1);
					const std::string_view flag = std::string_view(a_arg).substr(comma + 1, next == std::string::npos ? std::string::npos : next - comma - 1);
					if (flag == "up")
						release = true;
					else if (flag == "mapped")
						mapped = true;
					else if (flag == "once")
						once = true;
					else
						flagsGood = false;
					comma = next;
				}
				if (read < 1 || code == 0 || code > 0xFF || !flagsGood) {
					a_error = fmt::format("'{}' is not <scan code>[,up][,mapped][,once] with a scan code 1-255", a_arg);
					return false;
				}
				AddTask([code, release, mapped, once] {
					std::string userEvent;
					if (mapped)
						if (const auto* map = RE::ControlMap::GetSingleton())
							userEvent = map->GetUserEventName(code, RE::INPUT_DEVICE::kKeyboard);
					if (!mapped) {
						SendDiKey(code, userEvent, release ? 0.0f : 1.0f, release ? 0.1f : 0.0f);
						return;
					}
					// A mapped key goes out in the next input poll, where the engine's handlers take input, and stays held there.
					auto& keys = HeldKeys();
					std::erase_if(keys, [&](const HeldKey& a_key) { return a_key.code == code; });
					keys.push_back({ code, userEvent, release ? 0.1f : 0.0f, !release, !release && !once });
				});
				return true;
			});
			// "presentshot": <name>, the next present's back buffer saved as <run>/shots/<name>.png, after the frame copy and the other
			// plugins' overlays (ForeignDraws), so a shot of what the window shows. "shot" captures before them.
			RegisterCommand("presentshot", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg.empty()) {
					a_error = "a presented shot needs a name";
					return false;
				}
				auto directory = RunDirectory();
				directory = directory.empty() ? logger::log_directory().value_or(std::filesystem::path{}) / "dclf-shots" : directory / "shots";
				std::error_code error;
				std::filesystem::create_directories(directory, error);
				RenderGraph::Engine::Tripwire::ForeignDraws::RequestPresentedShot(directory / (a_arg + ".png"));
				return true;
			});
			// "foreignpresent": <count>, that many direct swap chain presents in a row from the main thread, as a plugin makes that shows
			// its own progress frames (PGLite's Apply). In native the render thread draws beside them, and none may end its frame.
			RegisterCommand("foreignpresent", [](const std::string& a_arg, std::string& a_error) {
				std::uint32_t count = 0;
				const auto parsed = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), count);
				if (parsed.ec != std::errc{} || parsed.ptr != a_arg.data() + a_arg.size() || !count || count > 10000) {
					a_error = fmt::format("'{}' is not a count from 1 to 10000", a_arg);
					return false;
				}
				AddTask([count] {
					auto* swapChain = globals::d3d::swapChain;
					if (!swapChain) {
						logger::error("[TEST] foreignpresent: no swap chain");
						return;
					}
					const auto start = std::chrono::steady_clock::now();
					std::uint32_t failed = 0;
					for (std::uint32_t i = 0; i < count; ++i)
						failed += FAILED(swapChain->Present(0, 0));
					logger::info("[TEST] foreignpresent: {} presents from the main thread in {:.0f} ms, {} failed", count,
						std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), failed);
				});
				return true;
			});
			// "foreigndepth": <updates>, a draw from outside CS and the game in each of that many game updates, binding the engine's main
			// depth and colour as another plugin would (Testing/ForeignDepth.h); "foreigndepth": check, the run fails when it drew but
			// native's side device read no engine texture.
			RegisterCommand("foreigndepth", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg == "check")
					return ForeignDepth::Check(a_error);
				std::uint32_t updates = 0;
				const auto parsed = std::from_chars(a_arg.data(), a_arg.data() + a_arg.size(), updates);
				if (parsed.ec != std::errc{} || parsed.ptr != a_arg.data() + a_arg.size() || !updates || updates > 100000) {
					a_error = fmt::format("'{}' is not check or a count from 1 to 100000", a_arg);
					return false;
				}
				ForeignDepth::Start(updates);
				return true;
			});
			// "cursor": <x>,<y>, the menu cursor moved to that fraction of its bounds (MenuCursor::SetPosition, SE 80430 / AE 82542, which
			// sends the movies a mouse move), with its bounds and the engine's screen size logged. A shot then shows where the cursor
			// is drawn and what the open menu takes as hovered.
			RegisterCommand("cursor", [](const std::string& a_arg, std::string& a_error) {
				float x = 0.0f, y = 0.0f;
				if (std::sscanf(a_arg.c_str(), "%f,%f", &x, &y) != 2 || x < 0.0f || x > 1.0f || y < 0.0f || y > 1.0f) {
					a_error = fmt::format("'{}' is not <x>,<y> as fractions of the cursor's bounds", a_arg);
					return false;
				}
				AddTask([x, y] {
					auto* cursor = RE::MenuCursor::GetSingleton();
					const auto* graphics = RE::BSGraphics::State::GetSingleton();
					if (!cursor || !graphics)
						return;
					auto& data = cursor->GetRuntimeData();
					const float left = data.safeZoneX, top = data.safeZoneY, right = data.screenWidthX, bottom = data.screenWidthY;
					using SetPosition = void (*)(RE::MenuCursor*, float, float);
					static REL::Relocation<SetPosition> setPosition{ REL::RelocationID(80430, 82542) };
					setPosition(cursor, left + x * (right - left), top + y * (bottom - top));
					logger::info("[TEST] cursor: at ({:.0f}, {:.0f}) in bounds ({:.0f}, {:.0f})-({:.0f}, {:.0f}); engine screen {}x{}, frame buffer viewport {}x{}",
						data.cursorPosX, data.cursorPosY, left, top, right, bottom, graphics->screenWidth, graphics->screenHeight, graphics->frameBufferViewport[0],
						graphics->frameBufferViewport[1]);
				});
				return true;
			});
			// "save": <name>; "load": <name>|recent. Through the save manager: the console's save and load do nothing as a compiled script.
			RegisterCommand("save", [](const std::string& a_arg, std::string& a_error) {
				auto* manager = RE::BGSSaveLoadManager::GetSingleton();
				if (!manager || a_arg.empty()) {
					a_error = "no save manager or no name";
					return false;
				}
				manager->Save(a_arg.c_str());
				return true;
			});
			RegisterCommand("load", [](const std::string& a_arg, std::string& a_error) {
				auto* manager = RE::BGSSaveLoadManager::GetSingleton();
				if (!manager || a_arg.empty()) {
					a_error = "no save manager or no name";
					return false;
				}
				if (a_arg == "recent")
					manager->LoadMostRecentSaveGame();
				else
					manager->Load(a_arg.c_str());
				return true;
			});
			// "bink": <file>, a Bink movie from Data\Video, played at the main thread's next frame-job wait.
			RegisterCommand("bink", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg.empty()) {
					a_error = "no file";
					return false;
				}
				RenderGraph::Engine::Bink::RequestPlay(a_arg);
				return true;
			});
			// "fg": off|fsr|dlss, frame generation as the Upscaling menu switches it.
			RegisterCommand("fg", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "off" && a_arg != "fsr" && a_arg != "dlss") {
					a_error = "not off, fsr or dlss";
					return false;
				}
				Upscaling::RequestFrameGenTest(a_arg == "off" ? 0 : a_arg == "fsr" ? 1 :
																					 2);
				return true;
			});
			// "upscale": none|taa|fsr|dlss|xess, the upscale method as the Upscaling menu sets it.
			RegisterCommand("upscale", [](const std::string& a_arg, std::string& a_error) {
				static constexpr std::array<std::string_view, 5> kMethods{ "none", "taa", "fsr", "dlss", "xess" };
				const auto found = std::ranges::find(kMethods, a_arg);
				if (found == kMethods.end()) {
					a_error = "not none, taa, fsr, dlss or xess";
					return false;
				}
				Upscaling::RequestUpscaleTest(static_cast<int>(found - kMethods.begin()));
				return true;
			});
			// "pp": <effect type>=0|1, a Post Processing effect's menu toggle.
			RegisterCommand("pp", [](const std::string& a_arg, std::string& a_error) {
				const auto separator = a_arg.rfind('=');
				const auto type = a_arg.substr(0, separator);
				bool found = false;
				for (auto& pipe : globals::features::postProcessing.pipeline)
					if (pipe && pipe->GetType() == type) {
						pipe->enabled = separator == std::string::npos || a_arg.substr(separator + 1) != "0";
						found = true;
					}
				if (!found)
					a_error = fmt::format("no Post Processing effect '{}'", type);
				return found;
			});
			// "e11": <CATEGORY>.<Key>=<value>, an Effects11 setting as its editor writes it (a bool as true|false|1|0, else a float),
			// "EFFECT.EnableBloom=false". "e11": clear-shader-cache, the menu's shader cache clear for Effects11.
			RegisterCommand("e11", [](const std::string& a_arg, std::string& a_error) {
				auto& effects11 = globals::features::effects11;
				if (!effects11.loaded) {
					a_error = "Effects11 is not loaded";
					return false;
				}
				if (a_arg == "clear-shader-cache") {
					effects11.ClearShaderCache();
					logger::info("[TEST] e11 clear-shader-cache");
					return true;
				}
				const auto dot = a_arg.find('.');
				const auto equals = a_arg.find('=');
				if (dot == std::string::npos || equals == std::string::npos || equals < dot) {
					a_error = fmt::format("'{}' is not <CATEGORY>.<Key>=<value> or clear-shader-cache", a_arg);
					return false;
				}
				const auto category = a_arg.substr(0, dot);
				const auto key = a_arg.substr(dot + 1, equals - dot - 1);
				const auto value = a_arg.substr(equals + 1);
				auto& settings = SettingManager::GetSingleton();
				const auto* info = settings.GetSettingInfo(key, category);
				if (!info) {
					a_error = fmt::format("Effects11 has no setting {}.{}", category, key);
					return false;
				}
				const auto id = info->id;
				if (info->type == SettingType::Bool) {
					if (value != "true" && value != "false" && value != "1" && value != "0") {
						a_error = fmt::format("'{}' is not true, false, 1 or 0", value);
						return false;
					}
					settings.SetValue<bool>(id, value == "true" || value == "1");
				} else if (info->type == SettingType::Float) {
					float number = 0.0f;
					const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
					if (error != std::errc{} || end != value.data() + value.size()) {
						a_error = fmt::format("'{}' is not a number", value);
						return false;
					}
					settings.SetValue<float>(id, number);
				} else {
					a_error = fmt::format("{}.{} is a time-of-day setting, which e11 does not write", category, key);
					return false;
				}
				logger::info("[TEST] e11 {}.{} = {}", category, key, value);
				return true;
			});
			// "hdr": 0|1, HDR Display's Enable HDR as its Advanced override sets it.
			RegisterCommand("hdr", [](const std::string& a_arg, std::string& a_error) {
				auto& hdr = globals::features::hdrDisplay;
				if (!hdr.loaded) {
					a_error = "HDR Display is not loaded";
					return false;
				}
				{
					std::lock_guard lock(hdr.settingsMutex);
					hdr.settings.enableHDR = a_arg == "1";
				}
				return true;
			});
			// "capture": [<seconds>], the menu's diagnostic capture. "telemetry": <label>|off, a BasicTelemetry session for this phase.
			RegisterCommand("capture", [](const std::string& a_arg, std::string&) {
				DCLF::Capture::Request(a_arg.empty() ? 10.0f : std::strtof(a_arg.c_str(), nullptr), true);
				return true;
			});
			// "graph-trace": every epoch's schedule at the next frame, into graph-trace-<frame>/ in the log folder.
			RegisterCommand("graph-trace", [](const std::string&, std::string&) {
				RenderGraph::Frame::Recipes::RequestGraphTrace();
				return true;
			});
			RegisterCommand("telemetry", [](const std::string& a_arg, std::string&) {
				DCLF::Diagnostics::TelemetryPhase(a_arg);
				return true;
			});

			// The VRAM spill lab's commands (Vram/SpillLab.h), which take their old "dclf:" lines.
			for (const char* name : { "spill", "demote", "frame-window", "ballast" })
				RegisterCommand(name, [name = std::string(name)](const std::string& a_arg, std::string& a_error) {
					if (Vram::SpillLab::Command(fmt::format("dclf:{}={}", name, a_arg)))
						return true;
					a_error = "the spill lab did not take it";
					return false;
				});

			// Waits: "shaders" (the compile queue is empty); "capture-done" (the last "capture" is packaged); "signal:<name>" is built in (WaitHolds).
			RegisterWait("shaders", [] { return !SIE::ShaderCache::Instance().IsCompiling(); });
			// What keeps to the video memory target has stopped acting: use, the windows' bytes and the pull-back have stayed put for
			// longer than a cell-unload step and its first hold take.
			RegisterWait("vram-settled", [] {
				using Clock = std::chrono::steady_clock;
				struct Figures
				{
					std::uint64_t usage = 0, resident = 0;
					float distance = 0.0f, visible = 0.0f;
				};
				static Figures held;
				static Clock::time_point since{}, next{};
				const auto now = Clock::now();
				if (now < next)
					return false;
				// Not asked for a while: another step's wait.
				if (now - next > std::chrono::seconds(1))
					since = {};
				next = now + std::chrono::milliseconds(250);
				const auto stats = TextureStreaming::GetStats();
				const Figures figures{ Vram::DeviceLocalUsage(), stats.residentBytes, stats.distancePullback, stats.visiblePullback };
				const auto apart = [](std::uint64_t a_a, std::uint64_t a_b) { return (a_a > a_b ? a_a - a_b : a_b - a_a) > (32ull << 20); };
				if (since == Clock::time_point{} || apart(figures.usage, held.usage) || apart(figures.resident, held.resident) || figures.distance != held.distance ||
					figures.visible != held.visible) {
					held = figures;
					since = now;
					return false;
				}
				if (now - since < std::chrono::seconds(4))
					return false;
				logger::info("[TEST] video memory use is settled at {} MiB, windows {} MiB, pulled back {:.2f} mips by distance and {:.2f} on screen", figures.usage >> 20,
					figures.resident >> 20, figures.distance, figures.visible);
				since = {};
				return true;
			});
			RegisterWait("capture-done", [] { return DCLF::Capture::GetStatus().phase == DCLF::Capture::Phase::Idle; });
		}
	}

	void RegisterCommand(std::string a_name, Command a_command)
	{
		auto& registry = Commands();
		std::scoped_lock lock(registry.mutex);
		registry.commands[std::move(a_name)] = std::move(a_command);
	}

	void RegisterCommandPrefix(std::string a_prefix, PrefixCommand a_command)
	{
		auto& registry = Commands();
		std::scoped_lock lock(registry.mutex);
		registry.prefixes.emplace_back(std::move(a_prefix), std::move(a_command));
	}

	bool HasCommand(std::string_view a_name)
	{
		RegisterGenericCommands();
		auto& registry = Commands();
		std::scoped_lock lock(registry.mutex);
		if (registry.commands.contains(a_name))
			return true;
		return std::ranges::any_of(registry.prefixes, [&](const auto& a_prefix) { return a_name.starts_with(a_prefix.first); });
	}

	void RegisterFeatureCommand(std::string a_owner, std::string a_name, Command a_command)
	{
		auto& registry = Commands();
		std::scoped_lock lock(registry.mutex);
		registry.featureCommands[a_owner + "." + a_name] = std::move(a_command);
	}

	bool RunFeatureCommand(std::string_view a_owner, std::string_view a_name, const std::string& a_arg, std::string& a_error)
	{
		auto& registry = Commands();
		const std::string key = fmt::format("{}.{}", a_owner, a_name);
		Command command;
		std::string known;
		{
			std::scoped_lock lock(registry.mutex);
			if (const auto found = registry.featureCommands.find(key); found != registry.featureCommands.end())
				command = found->second;
			else
				for (const auto& entry : registry.featureCommands)
					if (entry.first.starts_with(fmt::format("{}.", a_owner)))
						known += (known.empty() ? "" : ", ") + entry.first;
		}
		if (!command) {
			a_error = fmt::format("no test command '{}' is registered (known for {}: {})", key, a_owner, known.empty() ? "none" : known);
			return false;
		}
		return command(a_arg, a_error);
	}

	void RegisterWait(std::string a_name, std::function<bool()> a_holds)
	{
		auto& registry = Commands();
		std::scoped_lock lock(registry.mutex);
		registry.waits[std::move(a_name)] = std::move(a_holds);
	}

	void RegisterGenericCommands()
	{
		static std::once_flag once;
		std::call_once(once, RegisterGeneric);
	}

	bool RunCommand(const std::string& a_name, const std::string& a_arg, std::string& a_error)
	{
		// A command can run engine code (a coc, a placeatme, a kill): the simulation lane's tail must not run beside it.
		Simulation::Lane::JoinTail();
		RegisterGenericCommands();
		auto& registry = Commands();
		Command command;
		PrefixCommand prefixCommand;
		{
			std::scoped_lock lock(registry.mutex);
			if (const auto found = registry.commands.find(a_name); found != registry.commands.end())
				command = found->second;
			else
				for (const auto& [prefix, handler] : registry.prefixes)
					if (a_name.starts_with(prefix))
						prefixCommand = handler;
		}
		if (command)
			return command(a_arg, a_error);
		if (prefixCommand)
			return prefixCommand(a_name, a_arg, a_error);
		a_error = fmt::format("no command '{}' is registered{}", a_name, a_name.starts_with("dclf:") ? " (DCLF did not install?)" : "");
		return false;
	}

	bool WaitHolds(const std::string& a_condition, bool& a_known)
	{
		auto& registry = Commands();
		a_known = true;
		std::function<bool()> holds;
		{
			std::scoped_lock lock(registry.mutex);
			if (a_condition.starts_with("signal:"))
				return registry.signals.erase(a_condition.substr(7)) != 0;
			if (const auto found = registry.waits.find(a_condition); found != registry.waits.end())
				holds = found->second;
		}
		if (!holds) {
			a_known = false;
			return true;
		}
		return holds();
	}

	void TurnPlayer(float a_radians)
	{
		AddTask([a_radians] {
			if (auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton()))
				player->SetHeading(player->GetAngleZ() + a_radians);
		});
	}

	std::vector<HeldKey>& HeldKeys()
	{
		static std::vector<HeldKey> keys;
		return keys;
	}

	void SendDiKey(std::uint32_t a_code, const std::string& a_userEvent, float a_value, float a_held)
	{
		auto* devices = RE::BSInputDeviceManager::GetSingleton();
		if (!devices)
			return;
		const auto site = REL::RelocationID(67315, 68617).address() + 0x7B;
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(site);
		if (bytes[0] != 0xE8) {
			logger::warn("[TEST] dikey: the input dispatch call site holds {:#x}, not a call", bytes[0]);
			return;
		}
		using Dispatch = void (*)(RE::BSTEventSource<RE::InputEvent*>*, RE::InputEvent* const*);
		const auto target = reinterpret_cast<Dispatch>(site + 5 + *reinterpret_cast<const std::int32_t*>(bytes + 1));
		// Left to the heap, as "key" leaves its events. A release carries a held time, as the engine's own does.
		RE::InputEvent* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kKeyboard, RE::BSFixedString(a_userEvent.c_str()), a_code, a_value, a_held);
		if (!event)
			return;
		target(devices, &event);
		if (a_held == 0.0f || a_value == 0.0f)
			logger::info("[TEST] dikey: scan code {:#x} '{}' {} sent through {:#x}", a_code, a_userEvent, a_value == 0.0f ? "released" : "pressed", reinterpret_cast<std::uintptr_t>(target));
	}

	void MovePlayer(float a_units)
	{
		AddTask([a_units] {
			if (auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton())) {
				auto position = player->GetPosition();
				const float heading = player->GetAngleZ();
				position.x += std::sin(heading) * a_units;
				position.y += std::cos(heading) * a_units;
				player->SetPosition(position, true);
			}
		});
	}

	void SteerRoute()
	{
		AddTask([] {
			auto& route = Route();
			route.posted.store(false, std::memory_order_release);
			auto* controls = RE::PlayerControls::GetSingleton();
			auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
			if (!controls || !player || !route.active.load(std::memory_order_acquire))
				return;
			const auto position = player->GetPosition();
			if (route.started)
				route.distance += std::hypot(position.x - route.last.x, position.y - route.last.y);
			route.started = true;
			route.last = position;
			const auto& target = route.points[route.next];
			if (std::hypot(target.first - position.x, target.second - position.y) < kRouteReach) {
				logger::info("[Testing] route: point {} of {} reached at ({:.0f}, {:.0f}, {:.0f}), {:.0f} units run", route.next + 1, route.points.size(), position.x,
					position.y, position.z, route.distance);
				if (++route.next == route.points.size()) {
					controls->data.autoMove = false;
					route.active.store(false, std::memory_order_release);
					auto& registry = Commands();
					std::scoped_lock lock(registry.mutex);
					registry.signals.insert(route.signal);
					return;
				}
			}
			if (const auto now = std::chrono::steady_clock::now(); now - route.logged > std::chrono::seconds(2)) {
				route.logged = now;
				logger::info("[Testing] route: at ({:.0f}, {:.0f}, {:.0f}), heading for point {} of {}, {:.0f} units run", position.x, position.y, position.z,
					route.next + 1, route.points.size(), route.distance);
			}
			// The game's own auto-move: the movement handler's path, so the character controller, animation and camera run as with a
			// held key, and cells load as the grid shifts. The heading points at the next point, so the path does not depend on the
			// frame rate.
			const auto& point = route.points[route.next];
			const auto now = std::chrono::steady_clock::now();
			if (now - route.checked > std::chrono::seconds(1)) {
				if (route.checked != std::chrono::steady_clock::time_point{} && now > route.sidestepUntil &&
					std::hypot(position.x - route.checkedAt.x, position.y - route.checkedAt.y) < 100.0f) {
					route.sidestepUntil = now + std::chrono::seconds(1);
					logger::info("[Testing] route: stuck at ({:.0f}, {:.0f}), stepping right", position.x, position.y);
				}
				route.checked = now;
				route.checkedAt = position;
			}
			controls->data.autoMove = true;
			controls->data.running = true;
			const float sidestep = now < route.sidestepUntil ? 1.5707964f : 0.0f;
			player->SetHeading(std::atan2(point.first - position.x, point.second - position.y) + sidestep);
		});
	}

	namespace
	{
		/**
		 * @brief One player update of a flight: the player moves along the leg by the update's game seconds, at the flight's height over
		 * the ground. Main thread, inside the player's update, where the engine moves the player's character controller itself.
		 */
		void StepFly(RE::PlayerCharacter* a_player, float a_delta)
		{
			auto& fly = Fly();
			auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
			if (!tes || !fly.active.load(std::memory_order_acquire))
				return;
			const auto now = std::chrono::steady_clock::now();
			auto position = a_player->GetPosition();
			const auto give = [](const std::string& a_signal) {
				if (a_signal.empty())
					return;
				auto& registry = Commands();
				std::scoped_lock lock(registry.mutex);
				registry.signals.insert(a_signal);
			};
			if (!fly.started) {
				fly.started = true;
				fly.began = fly.logged = now;
				fly.x = position.x, fly.y = position.y, fly.z = position.z;
				if (fly.holding)
					fly.x = fly.warp.first, fly.y = fly.warp.second;
				else
					give(fly.startSignal);
			}
			// A segment's start: held at the warp point, at the flight's height once the land under it is known, facing the leg.
			if (fly.holding) {
				position.x = fly.x, position.y = fly.y;
				const auto target = fly.points[fly.next];
				a_player->SetHeading(std::atan2(target.first - position.x, target.second - position.y));
				float ground = 0.0f;
				auto* cell = a_player->GetParentCell();
				if (cell && cell->IsAttached() && tes->GetLandHeight(position, ground)) {
					if (const float water = tes->GetWaterHeight(position, cell); water > -1.0e6f && water < 1.0e6f)
						ground = std::max(ground, water);
					fly.z = ground + fly.height;
					if (!fly.landed) {
						fly.landed = now;
						logger::info("[Testing] fly: land attached at the segment's start after {:.1f} s", std::chrono::duration<float>(now - fly.began).count());
					}
				}
				position.z = fly.z;
				a_player->SetLooking(0.15f);
				a_player->SetPosition(position, true);
				if (fly.landed && now - *fly.landed >= std::chrono::duration<float>(fly.settle)) {
					fly.holding = false;
					fly.began = fly.logged = now;
					logger::info("[Testing] fly: segment starts at {:.1f} s of flight, at ({:.0f}, {:.0f}, {:.0f})", fly.distance / fly.speed, position.x, position.y, position.z);
					give(fly.startSignal);
				}
				return;
			}
			// A border region holds the player back. After 120 updates of that the leg is given up, from where the player is.
			fly.blocked = std::hypot(position.x - fly.x, position.y - fly.y) > 1000.0f ? fly.blocked + 1 : 0u;
			if (fly.blocked > 120) {
				logger::info("[Testing] fly: held at ({:.0f}, {:.0f}) short of point {} of {}, going on to the next", position.x, position.y, fly.next + 1, fly.points.size());
				fly.blocked = 0;
				fly.x = position.x, fly.y = position.y;
				if (fly.next + 1 < fly.points.size())
					++fly.next;
			}
			position.x = fly.x, position.y = fly.y;
			const float dt = std::max(a_delta, 0.0f);
			const auto target = fly.points[fly.next];
			const float dx = target.first - position.x, dy = target.second - position.y;
			const float left = std::hypot(dx, dy);
			const float step = std::min(left, fly.speed * dt);
			if (left > 0.0f) {
				position.x += dx / left * step;
				position.y += dy / left * step;
				a_player->SetHeading(std::atan2(dx, dy));
			}
			fly.distance += step;
			// The ground here and a little ahead, or the water over it. Cells not attached yet keep the height.
			float ground = -std::numeric_limits<float>::infinity();
			for (const float ahead : { 0.0f, 1500.0f }) {
				RE::NiPoint3 probe = position;
				if (left > 0.0f) {
					probe.x += dx / left * ahead;
					probe.y += dy / left * ahead;
				}
				if (float h = 0.0f; tes->GetLandHeight(probe, h))
					ground = std::max(ground, h);
				if (const float water = tes->GetWaterHeight(probe, a_player->GetParentCell()); water > -1.0e6f && water < 1.0e6f)
					ground = std::max(ground, water);
			}
			if (std::isfinite(ground)) {
				const float wanted = ground + fly.height;
				const float climb = fly.speed * dt;
				fly.z += std::clamp(wanted - fly.z, -climb, climb);
			}
			position.z = fly.z;
			fly.x = position.x, fly.y = position.y;
			a_player->SetLooking(0.15f);
			a_player->SetPosition(position, true);
			if (auto* cell = a_player->GetParentCell(); cell && cell->IsExteriorCell()) {
				const auto* coordinates = cell->GetCoordinates();
				if (coordinates && (coordinates->cellX != fly.cellX || coordinates->cellY != fly.cellY || fly.cells == 0)) {
					fly.cellX = coordinates->cellX;
					fly.cellY = coordinates->cellY;
					++fly.cells;
				}
			}
			const float seconds = std::chrono::duration<float>(now - fly.began).count();
			if (now - fly.logged > std::chrono::seconds(5)) {
				fly.logged = now;
				logger::info("[Testing] fly: at ({:.0f}, {:.0f}, {:.0f}), cell ({}, {}), point {} of {}, {:.0f} units, {} cells in {:.0f} s", position.x, position.y,
					position.z, fly.cellX, fly.cellY, fly.next + 1, fly.points.size(), fly.distance, fly.cells, seconds);
			}
			if (fly.distance >= fly.endDistance) {
				logger::info("[Testing] fly: segment ends at {:.1f} s of flight, at ({:.0f}, {:.0f}, {:.0f}), {} cells in {:.0f} s", fly.distance / fly.speed, position.x,
					position.y, position.z, fly.cells, seconds);
				fly.active.store(false, std::memory_order_release);
				give(fly.signal);
				return;
			}
			if (step >= left) {
				logger::info("[Testing] fly: point {} of {} reached at ({:.0f}, {:.0f}, {:.0f}), {:.0f} units, {} cells in {:.0f} s", fly.next + 1, fly.points.size(),
					position.x, position.y, position.z, fly.distance, fly.cells, seconds);
				if (++fly.next == fly.points.size()) {
					fly.active.store(false, std::memory_order_release);
					give(fly.signal);
				}
			}
		}

		// PlayerCharacter::Update (VTABLE_PlayerCharacter[0] slot 0xAD), called from Main::UpdatePlayer once a game update while the game
		// is not paused. A running flight steps here, before the engine's own update of the player reads the position.
		struct PlayerUpdate
		{
			static void thunk(RE::PlayerCharacter* a_player, float a_delta)
			{
				if (Fly().active.load(std::memory_order_acquire))
					StepFly(a_player, a_delta);
				func(a_player, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallCommandHooks()
	{
		if (!Configured() || REL::Module::IsVR())
			return;
		stl::write_vfunc<0xAD, PlayerUpdate>(RE::VTABLE_PlayerCharacter[0]);
		g_playerHooked.store(true, std::memory_order_release);
		logger::info("[Testing] hooked PlayerCharacter::Update for the fly command");
	}

	void DispatchHeldKeys(InputDispatch a_dispatch, RE::BSTEventSource<RE::InputEvent*>* a_dispatcher)
	{
		auto& keys = HeldKeys();
		if (keys.empty())
			return;
		static auto last = std::chrono::steady_clock::now();
		const auto now = std::chrono::steady_clock::now();
		const float step = std::chrono::duration<float>(now - last).count();
		last = now;
		// One chain, as a poll sends its events: the player's controls take their movement vector from each dispatch's events anew.
		RE::InputEvent* first = nullptr;
		RE::InputEvent** link = &first;
		for (auto& key : keys) {
			// The first event is the press (no held time) or the release; a held key's later ones carry the time since the press.
			if (key.sent && key.down)
				key.held += step;
			// Left to the heap, as "key" leaves its events.
			if (RE::InputEvent* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kKeyboard, RE::BSFixedString(key.userEvent.c_str()), key.code, key.down ? 1.0f : 0.0f, key.held)) {
				*link = event;
				link = &event->next;
			}
			if (!key.sent)
				logger::info("[TEST] dikey: scan code {:#x} '{}' {} in the input poll", key.code, key.userEvent, key.down ? "pressed" : "released");
			key.sent = true;
		}
		if (first)
			a_dispatch(a_dispatcher, &first);
		std::erase_if(keys, [](const HeldKey& a_key) { return !a_key.hold; });
	}

	LookCounts TakeLookCounts()
	{
		const auto step = g_lookStep.exchange(0, std::memory_order_acq_rel);
		const auto stepY = g_lookStepY.exchange(0, std::memory_order_acq_rel);
		if (step || stepY)
			StallProbe::OnLookStep(step, stepY);
		return { g_lookSteady.load(std::memory_order_acquire) + step, g_lookSteadyY.load(std::memory_order_acquire) + stepY };
	}

	std::int32_t TakeLookAngle()
	{
		return g_lookAngle.exchange(0, std::memory_order_acq_rel);
	}

	void ApplyLook(LookCounts a_counts)
	{
		CameraLatency::LateLook::ApplyTestLook(a_counts.x, a_counts.y);
	}

	void TickCommands()
	{
		Cast::OnFrame();
		LoadScreenCycle::OnFrame();
		TickDrag();
		TickMouseSweep();
		if (moving.frames) {
			--moving.frames;
			MovePlayer(moving.amount);
		}
		if (turning.frames) {
			--turning.frames;
			TurnPlayer(turning.amount * 0.017453292f);
		}
		if (Route().active.load(std::memory_order_acquire) && !Route().posted.exchange(true, std::memory_order_acq_rel))
			SteerRoute();
	}
}

#else

namespace Testing
{
	void RegisterCommand(std::string, Command) {}
	void RegisterCommandPrefix(std::string, std::function<bool(const std::string&, const std::string&, std::string&)>) {}
	bool HasCommand(std::string_view) { return false; }
	void RegisterFeatureCommand(std::string, std::string, Command) {}
	bool RunFeatureCommand(std::string_view, std::string_view, const std::string&, std::string& a_error)
	{
		a_error = "test commands are not in Release builds";
		return false;
	}
	void RegisterWait(std::string, std::function<bool()>) {}
	LookCounts TakeLookCounts() { return {}; }
	std::int32_t TakeLookAngle() { return 0; }
	void ApplyLook(LookCounts) {}
	void DispatchHeldKeys(InputDispatch, RE::BSTEventSource<RE::InputEvent*>*) {}
	void RegisterExitReport(std::function<void()>) {}
	bool RunCommandLine(const std::string&, std::string& a_error)
	{
		a_error = "test commands are not in Release builds";
		return false;
	}
	void QueueCommandLine(std::string) {}
	void OnGameUpdate() {}
	void OnFrameEnd() {}
	void OnGamePresent() {}
	void InstallCommandHooks() {}
}

#endif
