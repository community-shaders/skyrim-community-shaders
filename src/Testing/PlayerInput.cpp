// The test runner's player input: the move, turn, look, mouse, route and fly commands, the held keys, and the player update hook.
// Release builds (CS_RELEASE_PROFILE) have none of it (Commands.cpp holds their stubs).
#include "Testing/Internal.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Features/CameraLatencyFix/LateLook.h"
#	include "Snapshot/EngineReads.h"
#	include "Snapshot/FrameCamera.h"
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
#	include "EnginePorts/Bink/Bink.h"
#	include "EnginePorts/Targets/EngineTargetSet.h"
#	include "EnginePorts/Tripwire/ForeignDraws.h"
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

		// The "mouse sweep": a yaw (or pitch) sweep back and forth about the heading it starts from, a fixed count each game frame
		// (TickCommands).
		struct MouseSweep
		{
			std::int32_t counts = 0;          // a frame, signed: the first half pass's direction
			bool pitch = false;               // y counts (down) rather than x
			std::uint32_t framesPerPass = 0;  // a full pass, end to end
			std::uint32_t passesLeft = 0;     // full passes still to go
			std::uint32_t framesLeft = 0;     // in the current leg
			bool returning = false;           // the last half pass, back to the start
			bool look = false;                // through "look"'s one-poll step: no input thread (guest and D3D11 modes)
		} sweep;

		/**
		 * @brief "mouse sweep:<counts>:<frames>:<passes>": from the current heading, a half pass of <frames>/2 game frames, then <passes>
		 * full passes of <frames> frames alternating direction, then a half pass back, each frame adding <counts> mouse counts (the sign
		 * is the first direction). "mouse sweep-pitch:..." is the same in y counts, positive down. It runs on the game frames by itself,
		 * so a step that waits (a burst's files, a shot) never stretches a pass, and it ends where it began. 35 counts a frame is about
		 * 1.6 degrees at the default sensitivity. sweep:0 stops either. Without the input thread (guest and D3D11 modes) the counts go
		 * through "look"'s one-poll step instead, so they join the look vector the poll leaves rather than the mouse read.
		 */
		bool StartMouseSweep(std::string_view a_arg, bool a_pitch, std::string& a_error)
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
			sweep = { .counts = counts, .pitch = a_pitch, .framesPerPass = frames, .passesLeft = passes, .framesLeft = frames / 2, .look = !Input::Thread::Running() };
			logger::info("[TEST] mouse sweep ({}): {} counts a frame, {} frames a pass, {} passes, from game snapshot {}{}", a_pitch ? "pitch" : "yaw", counts, frames, passes,
				Snapshot::LastGameId(), sweep.look ? ", through look steps (no input thread)" : "");
			return true;
		}

		/** @brief One game frame of the mouse sweep. */
		void TickMouseSweep()
		{
			if (!sweep.framesLeft)
				return;
			if (sweep.look)
				(sweep.pitch ? g_lookStepY : g_lookStep).fetch_add(sweep.counts, std::memory_order_acq_rel);
			else
				Input::Thread::Inject(sweep.pitch ? 0 : sweep.counts, sweep.pitch ? sweep.counts : 0);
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

		// The "stick" command's right stick. The poll hook reads it.
		std::atomic<float> g_stickX{ 0.0f }, g_stickY{ 0.0f };

		/** @brief "stick": <x>,<y> holds the right stick there, -1 to 1 (x right, y up), until the next call; 0,0 centres it. */
		bool SetStick(const std::string& a_arg, std::string& a_error)
		{
			if (!Input::Thread::Running()) {
				a_error = "the input thread is not running (native mode only)";
				return false;
			}
			float x = 0.0f, y = 0.0f;
			if (std::sscanf(a_arg.c_str(), "%f,%f", &x, &y) != 2 || std::abs(x) > 1.0f || std::abs(y) > 1.0f) {
				a_error = fmt::format("'{}' is not <x>,<y> from -1 to 1", a_arg);
				return false;
			}
			g_stickX.store(x, std::memory_order_relaxed);
			g_stickY.store(y, std::memory_order_relaxed);
			Input::Thread::SetTestStick(x, y);
			return true;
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
				return StartMouseSweep(std::string_view(a_arg).substr(6), false, a_error);
			if (a_arg.starts_with("sweep-pitch:"))
				return StartMouseSweep(std::string_view(a_arg).substr(12), true, a_error);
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
			std::vector<std::pair<float, std::string>> marks;  // signals to give on the way, by the distance they are given at, in order
			std::size_t nextMark = 0;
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
		 * the player starts moving; marks=<signal>@<s>,<signal>@<s>,... gives each signal once the player has flown that many seconds of
		 * the segment, so that steps can depend on the place and not on the machine's pace. A random path comes from the player's position when the step runs, so a segment of a config's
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
			std::vector<std::pair<float, std::string>> marks;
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
				else if (key == "marks") {
					std::stringstream list(value);
					for (std::string mark; std::getline(list, mark, ',');) {
						char name[64]{};
						float at = 0.0f;
						if (std::sscanf(mark.c_str(), "%63[^@]@%f", name, &at) != 2 || at < 0.0f) {
							a_error = fmt::format("'{}' is not <signal>@<s>", mark);
							return false;
						}
						marks.emplace_back(at, name);
					}
					std::ranges::stable_sort(marks, {}, &std::pair<float, std::string>::first);
				}
				else if ((key == "from" || key == "for" || key == "settle") && numeric)
					(key == "from" ? from : key == "for" ? length :
														   settle) = number;
				else {
					a_error = fmt::format("'{}' is not from=<s>, for=<s>, settle=<s>, start=<signal> or marks=<signal>@<s>,...", option);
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
			AddTask([points = std::move(points), signal = std::string(signal), startSignal = std::move(startSignal), marks = std::move(marks), speed, height, random, seed, legs, from, length,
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
				run.marks = std::move(marks);
				for (auto& mark : run.marks)
					mark.first = (from + mark.first) * speed;
				run.nextMark = 0;
				run.speed = speed;
				run.height = height;
				run.z = position.z;
				run.started = false;
				run.cells = 0;
				run.active.store(true, std::memory_order_release);
			});
			return true;
		}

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
	}

	void RegisterPlayerInputCommands()
	{
		RegisterCommand("move", [](const std::string& a_arg, std::string& a_error) { return ParseMotion(a_arg, moving, a_error); });
		RegisterCommand("turn", [](const std::string& a_arg, std::string& a_error) { return ParseMotion(a_arg, turning, a_error); });
		RegisterCommand("look", StartLook);
		RegisterCommand("mouse", StartMouse);
		RegisterCommand("stick", SetStick);
		RegisterCommand("route", StartRoute);
		RegisterCommand("fly", StartFly);
	}

	void TickPlayerInput()
	{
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
					GiveSignal(route.signal);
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
				GiveSignal(a_signal);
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
			for (; fly.nextMark < fly.marks.size() && fly.distance >= fly.marks[fly.nextMark].first; ++fly.nextMark)
				give(fly.marks[fly.nextMark].second);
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

	RE::InputEvent* const* WithStick(RE::InputEvent* const* a_events, RE::InputEvent*& a_head)
	{
		const float x = g_stickX.load(std::memory_order_relaxed), y = g_stickY.load(std::memory_order_relaxed);
		const auto* names = RE::UserEvents::GetSingleton();
		if ((x == 0.0f && y == 0.0f) || !names)
			return a_events;
		// One event for the session, as the gamepad's poll reuses its own.
		static auto* stick = [] {
			auto* event = RE::malloc<RE::ThumbstickEvent>();
			std::memset(static_cast<void*>(event), 0, sizeof(*event));
			SKSE::stl::emplace_vtable<RE::ThumbstickEvent>(event);
			event->eventType = RE::INPUT_EVENT_TYPE::kThumbstick;
			return event;
		}();
		stick->Init(RE::ThumbstickEvent::InputType::kRightThumbstick, RE::INPUT_DEVICE::kGamepad, x, y, names->look);
		stick->next = a_events ? *a_events : nullptr;
		a_head = stick;
		return &a_head;
	}

	void ApplyLook(LookCounts a_counts)
	{
		CameraLatency::LateLook::ApplyTestLook(a_counts.x, a_counts.y);
	}
}

#endif
