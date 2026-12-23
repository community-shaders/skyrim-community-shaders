// The presentation clocks: one per source of motion, mapping source time to wall time from arrivals. See PresentationClock.h.

#include "Snapshot/PresentationClock.h"

#include "Snapshot/GameCamera.h"
#include "Snapshot/Presented.h"

#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Mode.h"
#include "Simulation/Step.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>

namespace Snapshot::PresentationClock
{
	namespace
	{
		// A gap longer than this between two samples (a hitch, a pause the events missed) re-anchors the clock.
		constexpr double kGap = 0.25;
		// The period's bounds: 1000 to 10 samples a second.
		constexpr double kMinPeriod = 0.001, kMaxPeriod = 0.1;
		// How fast the offset follows arrivals, and how fast the jitter margin forgets a late sample (per sample).
		constexpr double kOffsetGain = 0.05, kMarginDecay = 0.97;
		// D rises fast (a late sample would stall the blend) and falls slowly (per render).
		constexpr double kDelayRise = 0.25, kDelayFall = 0.02;
		// A floor on the margin: the capture-to-publish and publish-to-adopt hop.
		constexpr double kMinMargin = 0.0005;

		double Seconds(std::chrono::steady_clock::time_point a_time)
		{
			return std::chrono::duration<double>(a_time.time_since_epoch()).count();
		}

		/** @brief One source's clock. Render owner. */
		struct Source
		{
			bool have = false;
			double newest = 0.0, previous = 0.0;  // source times of the last two samples
			double offset = 0.0;                  // wall = source + offset
			double period = 1.0 / 60.0;
			double margin = kMinMargin;
			double delay = 1.0 / 60.0 + kMinMargin;
			bool settle = true;  // the next render takes the target delay at once
			std::uint64_t samples = 0, anchors = 0, lateRenders = 0;

			double Target() const { return period + (std::min)(margin, period); }

			void Reset()
			{
				have = false;
				settle = true;
			}

			/** @brief A new sample: a_source seconds, arrived at a_arrival (wall seconds), a_steps source steps after the last one. */
			void Feed(double a_source, double a_arrival, std::uint64_t a_steps)
			{
				if (have && a_source <= newest)
					return;
				++samples;
				const double lateness = a_arrival - (a_source + offset);
				if (!have || a_source - newest > kGap * (std::max<std::uint64_t>)(a_steps, 1) || std::abs(lateness) > kGap) {
					offset = a_arrival - a_source;
					previous = newest = a_source;
					have = true;
					settle = true;
					++anchors;
					return;
				}
				const double step = (a_source - newest) / static_cast<double>((std::max<std::uint64_t>)(a_steps, 1));
				period += (std::clamp(step, kMinPeriod, kMaxPeriod) - period) * 0.1;
				offset += lateness * kOffsetGain;
				margin = (std::max)({ lateness - lateness * kOffsetGain, margin * kMarginDecay, kMinMargin });
				previous = newest;
				newest = a_source;
			}

			/** @brief This render's delay, eased toward the target. */
			void Ease()
			{
				const double target = Target();
				if (settle) {
					delay = target;
					settle = false;
				} else
					delay += (target - delay) * (target > delay ? kDelayRise : kDelayFall);
			}
		};

		/** @brief The render side's clocks. Render owner, except the stats. */
		struct State
		{
			std::array<Source, kClocks> sources{};
			Frame frame{};
			std::uint64_t mainId = 0, laneId = 0;
			bool inactive = true;
			float cameraAlpha = 1.0f;
			// Game time on the main clock: each adopted snapshot's game seconds and its previous snapshot's, by capture time.
			Presented<double, ClockTraits, 4> gameClock;
			std::uint64_t gameClockId = 0;  // the newest snapshot id fed to it
			std::atomic<std::uint64_t> resets{ 0 };
			// Copies for other threads.
			std::array<std::atomic<double>, kClocks> periodMs{}, marginMs{}, delayMs{};
			std::array<std::atomic<std::uint64_t>, kClocks> samples{}, anchors{}, lateRenders{};
			std::array<std::atomic<float>, kClocks> alpha{};
			std::atomic<bool> active{ false };
			std::atomic<int> lastEnabled{ -1 };  // the adopted value the log last named
		};

		State& Get()
		{
			static State state;
			return state;
		}

		/** @brief The setting and the newest capture's value. Any thread. */
		struct Settings
		{
			std::atomic<bool> setting{ true };
			std::atomic<bool> captured{ false };
			std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Held::Count)> held{};
		};

		Settings& GetSettings()
		{
			static Settings settings;
			return settings;
		}

		/** @brief CS_MOTION_INTERP's value when set: 1 on, 0 off. Read once. */
		std::optional<bool> Override()
		{
			static const std::optional<bool> value = []() -> std::optional<bool> {
				if (!Switches::IsSet("CS_MOTION_INTERP"))
					return std::nullopt;
				return !Switches::Off("CS_MOTION_INTERP");
			}();
			return value;
		}

		/** @brief One delay for both clocks: without the lane, every update steps everything. */
		bool OneClock()
		{
			return Simulation::Running() == Simulation::Variant::EngineUpdate;
		}

		void Publish(State& a_state)
		{
			for (std::size_t c = 0; c < kClocks; ++c) {
				const auto& s = a_state.sources[c];
				a_state.periodMs[c].store(s.period * 1000.0, std::memory_order_relaxed);
				a_state.marginMs[c].store(s.margin * 1000.0, std::memory_order_relaxed);
				a_state.delayMs[c].store(s.delay * 1000.0, std::memory_order_relaxed);
				a_state.samples[c].store(s.samples, std::memory_order_relaxed);
				a_state.anchors[c].store(s.anchors, std::memory_order_relaxed);
				a_state.lateRenders[c].store(s.lateRenders, std::memory_order_relaxed);
				a_state.alpha[c].store(a_state.frame.NewestAlpha(static_cast<Clock>(c)), std::memory_order_relaxed);
			}
			a_state.active.store(a_state.frame.active, std::memory_order_relaxed);
		}
	}

	bool Available()
	{
		// Lockstep renders each update once, right after it: there is nothing to blend between.
		static const bool native = RenderGraph::Engine::Native::Requested() && !RenderGraph::Mode::Lockstep();
		return native;
	}

	bool Setting()
	{
		return GetSettings().setting.load(std::memory_order_relaxed);
	}

	void SetSetting(bool a_on)
	{
		GetSettings().setting.store(a_on, std::memory_order_relaxed);
	}

	bool Overridden()
	{
		return Override().has_value();
	}

	bool Effective()
	{
		return Override().value_or(Setting());
	}

	bool LatchCapture()
	{
		auto& settings = GetSettings();
		const bool on = Available() && Effective();
		settings.captured.store(on, std::memory_order_relaxed);
		return on;
	}

	bool Enabled()
	{
		return GetSettings().captured.load(std::memory_order_relaxed);
	}

	void NoteHeld(Held a_kind, std::uint64_t a_count)
	{
		if (a_kind < Held::Count)
			GetSettings().held[static_cast<std::size_t>(a_kind)].store(a_count, std::memory_order_relaxed);
	}

	std::uint64_t HeldCount(Held a_kind)
	{
		return a_kind < Held::Count ? GetSettings().held[static_cast<std::size_t>(a_kind)].load(std::memory_order_relaxed) : 0;
	}

	float Frame::Alpha(Clock a_clock, double a_from, double a_to) const
	{
		if (!active)
			return 1.0f;
		return PairAlpha(present[static_cast<std::size_t>(a_clock)], a_from, a_to);
	}

	double MainTime(const FrameSnapshot& a_snapshot)
	{
		return MainTime(GameCameraAccess::Sample(a_snapshot));
	}

	double MainTime(const CameraSample& a_sample)
	{
		return static_cast<double>(a_sample.timeNs) * 1e-9;
	}

	double LaneTime(const Simulation::Publication::Step& a_step)
	{
		return a_step.time;
	}

	void BeginRender(const FrameSnapshot& a_snapshot, bool a_historyBreak)
	{
		static const bool registered = [] {
			::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
			return true;
		}();
		(void)registered;
		auto& state = Get();
		auto& frame = state.frame;
		auto& main = state.sources[static_cast<std::size_t>(Clock::Main)];
		auto& lane = state.sources[static_cast<std::size_t>(Clock::Lane)];
		state.cameraAlpha = 1.0f;
		// The adopted snapshot's setting: a change takes effect at the first render of the snapshot that carries it.
		const bool enabled = a_snapshot.motionInterp;
		frame.enabled = enabled;
		if (state.lastEnabled.exchange(enabled ? 1 : 0, std::memory_order_relaxed) != (enabled ? 1 : 0))
			logger::info("[PresClock] presentation interpolation {} ({})", enabled ? "on" : "off",
				!Available() ? "native renderer only" : Overridden() ? "CS_MOTION_INTERP" : "the Motion Interpolation setting");
		// An update that closed a pausing menu holds the paused camera. Fed as the first sample, it would stay on screen for the whole delay.
		const bool world = a_snapshot.kind == FrameKind::World && a_snapshot.gameRan && GameCameraAccess::Sample(a_snapshot).valid;
		if (!enabled || !world || a_historyBreak) {
			// One reset for a run of inactive renders.
			if (!state.inactive) {
				state.inactive = true;
				++frame.epoch;
				state.resets.fetch_add(1, std::memory_order_relaxed);
			}
			main.Reset();
			lane.Reset();
			frame.active = false;
			state.gameClock.Clear();
			state.gameClockId = 0;
			frame.snapshot = a_snapshot.id;
			frame.gameTime = a_snapshot.gameTime;
			// A break's own snapshot is the first sample after it.
			if (enabled && world) {
				state.mainId = a_snapshot.id;
				main.Feed(MainTime(a_snapshot), Seconds(a_snapshot.published), 1);
				if (a_snapshot.sim) {
					state.laneId = a_snapshot.sim->id;
					lane.Feed(LaneTime(*a_snapshot.sim), Seconds(a_snapshot.published), 1);
				}
			}
			Publish(state);
			return;
		}
		state.inactive = false;
		const double arrival = Seconds(a_snapshot.published);
		if (a_snapshot.id != state.mainId) {
			main.Feed(MainTime(a_snapshot), arrival, state.mainId && a_snapshot.id > state.mainId ? a_snapshot.id - state.mainId : 1);
			state.mainId = a_snapshot.id;
		}
		if (const auto& sim = a_snapshot.sim; sim && sim->id != state.laneId) {
			lane.Feed(LaneTime(*sim), arrival, state.laneId && sim->id > state.laneId ? sim->id - state.laneId : 1);
			state.laneId = sim->id;
		}
		const double now = Seconds(std::chrono::steady_clock::now());
		main.Ease();
		lane.Ease();
		const bool one = OneClock();
		frame.active = main.have;
		for (std::size_t c = 0; c < kClocks; ++c) {
			auto& source = state.sources[c];
			const double delay = one ? main.delay : source.delay;
			frame.present[c] = now - delay - source.offset;
			frame.newest[c] = source.newest;
			frame.previous[c] = source.previous;
			if (source.have && frame.present[c] > source.newest)
				++source.lateRenders;
		}
		// Game time: the previous snapshot's game seconds (less this one's step) at its capture, then this one's.
		auto& clock = state.gameClock;
		if (const auto& previous = GameCameraAccess::PreviousSample(a_snapshot); previous.valid && previous.timeNs && previous.id > state.gameClockId)
			clock.Push(MainTime(previous), a_snapshot.gameTime - a_snapshot.gameDelta);
		if (a_snapshot.id > state.gameClockId && GameCameraAccess::Sample(a_snapshot).timeNs) {
			clock.Push(MainTime(a_snapshot), a_snapshot.gameTime);
			state.gameClockId = a_snapshot.id;
		}
		const double before = frame.snapshot ? frame.gameTime : 0.0;
		double gameTime = a_snapshot.gameTime;
		clock.Evaluate(frame.present[static_cast<std::size_t>(Clock::Main)], frame.active, gameTime);
		frame.snapshot = a_snapshot.id;
		frame.gameTime = (std::max)(gameTime, (std::min)(before, a_snapshot.gameTime));
		Publish(state);
	}

	const Frame& Current()
	{
		return Get().frame;
	}

	double GameTime(const FrameSnapshot& a_snapshot)
	{
		const auto& frame = Get().frame;
		return frame.snapshot == a_snapshot.id ? frame.gameTime : a_snapshot.gameTime;
	}

	double StepGameTime(GameClock& a_clock, const FrameSnapshot& a_snapshot)
	{
		const double now = GameTime(a_snapshot);
		const double step = a_clock.started ? (std::max)(now - a_clock.at, 0.0) : 0.0;
		a_clock.at = a_clock.started ? (std::max)(now, a_clock.at) : now;
		a_clock.started = true;
		return step;
	}

	void NoteCameraAlpha(float a_alpha)
	{
		Get().cameraAlpha = a_alpha;
	}

	float CameraAlpha()
	{
		return Get().cameraAlpha;
	}

	Stats GetStats(Clock a_clock)
	{
		const auto& state = Get();
		const auto c = static_cast<std::size_t>(a_clock);
		Stats stats;
		stats.periodMs = state.periodMs[c].load(std::memory_order_relaxed);
		stats.marginMs = state.marginMs[c].load(std::memory_order_relaxed);
		stats.delayMs = state.delayMs[c].load(std::memory_order_relaxed);
		stats.samples = state.samples[c].load(std::memory_order_relaxed);
		stats.anchors = state.anchors[c].load(std::memory_order_relaxed);
		stats.lateRenders = state.lateRenders[c].load(std::memory_order_relaxed);
		stats.alpha = state.alpha[c].load(std::memory_order_relaxed);
		return stats;
	}

	std::uint64_t Resets()
	{
		return Get().resets.load(std::memory_order_relaxed);
	}

	bool Active()
	{
		return Get().active.load(std::memory_order_relaxed);
	}

	std::string StatsLine()
	{
		std::string out = fmt::format("[PresClock] {}; {} resets", Enabled() ? "on" : "off", Resets());
		constexpr std::array<const char*, kClocks> kNames{ "main", "lane" };
		for (std::size_t c = 0; c < kClocks; ++c) {
			const auto s = GetStats(static_cast<Clock>(c));
			out += fmt::format("; {}: period {:.2f} ms, margin {:.2f} ms, delay {:.2f} ms, {} samples, {} anchors, {} late renders", kNames[c], s.periodMs, s.marginMs,
				s.delayMs, s.samples, s.anchors, s.lateRenders);
		}
		return out;
	}
}
