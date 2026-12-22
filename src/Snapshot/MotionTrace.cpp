// The diagnostic capture's motion record. See MotionTrace.h.

#if !defined(CS_NO_DCLF_DIAGNOSTICS)

#include "Snapshot/MotionTrace.h"

#include "Snapshot/GameCamera.h"
#include "Snapshot/PresentationClock.h"

#include "Simulation/Publication.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <vector>

namespace Snapshot::MotionTrace
{
	namespace
	{
		using Clock = PresentationClock::Clock;
		constexpr std::size_t kClocks = PresentationClock::kClocks;
		// A capture's rows: ten seconds at several thousand a second fits.
		constexpr std::size_t kMaxRows = std::size_t(1) << 16;

		struct UpdateRow
		{
			std::int64_t published = 0, captured = 0, sealed = 0;  // steady-clock nanoseconds
			std::int64_t paced = 0;
			std::uint64_t snapshot = 0, step = 0;
			double gameTime = 0.0, stepTime = 0.0;
			float gameDelta = 0.0f, stepSeconds = 0.0f;
			bool world = false, paused = false;
			RE::NiPoint3 player{}, camera{};
		};

		struct RenderRow
		{
			std::int64_t at = 0;
			std::uint64_t snapshot = 0, epoch = 0;
			bool active = false, historyBreak = false;
			std::array<double, kClocks> present{}, newest{}, previous{};
			std::array<PresentationClock::Stats, kClocks> clocks{};
			double gameTime = 0.0;
			float cameraAlpha = 1.0f;
			RE::NiPoint3 eye{};
		};

		struct FirstPersonRow
		{
			std::int64_t at = 0;
			std::uint64_t id = 0;
			FirstPersonKind kind = FirstPersonKind::Eye;
			float point[3]{};
		};

		struct State
		{
			std::atomic<bool> on{ false };
			std::mutex mutex;
			std::int64_t start = 0;
			std::int64_t paced = 0;  // game thread: the cap's waits since the last row
			std::vector<UpdateRow> updates;
			std::vector<RenderRow> renders;
			std::vector<FirstPersonRow> firstPerson;
			std::uint64_t updatesDropped = 0, rendersDropped = 0, firstPersonDropped = 0;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		std::int64_t Ns(std::chrono::steady_clock::duration a_time)
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(a_time).count();
		}

		std::int64_t Now() { return Ns(std::chrono::steady_clock::now().time_since_epoch()); }

		template <class Row>
		void Add(State& a_state, std::vector<Row>& a_rows, std::uint64_t& a_dropped, const Row& a_row)
		{
			std::scoped_lock lock(a_state.mutex);
			if (!a_state.on.load(std::memory_order_relaxed))
				return;
			if (a_rows.size() < kMaxRows)
				a_rows.push_back(a_row);
			else
				++a_dropped;
		}

		/** @brief What a clock's motion shows: the presentation time, held between its last two samples. */
		double Shown(const RenderRow& a_row, std::size_t a_clock)
		{
			return a_row.active ? std::clamp(a_row.present[a_clock], a_row.previous[a_clock], a_row.newest[a_clock]) : a_row.newest[a_clock];
		}
	}

	void Begin()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.updates.clear();
		state.renders.clear();
		state.firstPerson.clear();
		state.updates.reserve(1024);
		state.renders.reserve(4096);
		state.updatesDropped = state.rendersDropped = state.firstPersonDropped = 0;
		state.start = Now();
		state.on.store(true, std::memory_order_release);
	}

	bool Recording() { return Get().on.load(std::memory_order_acquire); }

	Trace End()
	{
		auto& state = Get();
		std::vector<UpdateRow> updates;
		std::vector<RenderRow> renders;
		std::vector<FirstPersonRow> firstPerson;
		Trace out;
		std::int64_t start = 0;
		{
			std::scoped_lock lock(state.mutex);
			state.on.store(false, std::memory_order_release);
			updates.swap(state.updates);
			renders.swap(state.renders);
			firstPerson.swap(state.firstPerson);
			out.updatesDropped = state.updatesDropped;
			out.rendersDropped = state.rendersDropped;
			out.firstPersonDropped = state.firstPersonDropped;
			start = state.start;
		}
		const auto ms = [](std::int64_t a_ns) { return static_cast<double>(a_ns) * 1e-6; };

		out.updates =
			"ms,snapshot,world,paused,interval_ms,cap_wait_ms,work_ms,captured_ms,capture_to_publish_ms,game_delta_ms,game_time_s,step,steps,step_ms,"
			"step_time_s,step_sealed_ms,player_x,player_y,player_z,player_speed,camera_x,camera_y,camera_z\n";
		const UpdateRow* before = nullptr;
		for (const auto& u : updates) {
			const double interval = before ? ms(u.captured - before->captured) : 0.0;
			const double speed = before && u.captured > before->captured ? u.player.GetDistance(before->player) / (interval * 1e-3) : 0.0;
			out.updates += fmt::format("{:.3f},{},{:d},{:d},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.6f},{},{},{:.3f},{:.6f},{:.3f},{:.3f},{:.3f},{:.3f},{:.1f},{:.3f},{:.3f},{:.3f}\n",
				ms(u.published - start), u.snapshot, u.world, u.paused, interval, ms(u.paced), before ? ms(u.published - before->published - u.paced) : 0.0,
				ms(u.captured - start), ms(u.published - u.captured), u.gameDelta * 1000.0f, u.gameTime, u.step, before ? u.step - before->step : 0,
				u.stepSeconds * 1000.0f, u.stepTime, u.sealed ? ms(u.sealed - start) : 0.0, u.player.x, u.player.y, u.player.z, speed, u.camera.x, u.camera.y, u.camera.z);
			before = &u;
		}

		out.renders = "ms,snapshot,history_break,active,interval_ms";
		for (const char* clock : { "main", "lane" })
			for (const char* column : { "shown_rate", "alpha", "ahead_ms", "period_ms", "margin_ms", "delay_ms" })
				out.renders += fmt::format(",{}_{}", clock, column);
		out.renders += ",camera_alpha,game_time_s,eye_x,eye_y,eye_z\n";
		const RenderRow* last = nullptr;
		for (const auto& r : renders) {
			const double interval = last ? ms(r.at - last->at) : 0.0;
			out.renders += fmt::format("{:.3f},{},{:d},{:d},{:.3f}", ms(r.at - start), r.snapshot, r.historyBreak, r.active, interval);
			for (std::size_t c = 0; c < kClocks; ++c) {
				// A reset starts another run of samples, so nothing compares across it.
				const double rate = last && last->epoch == r.epoch && interval > 0.0 ? (Shown(r, c) - Shown(*last, c)) / (interval * 1e-3) : 1.0;
				const auto& clock = r.clocks[c];
				out.renders += fmt::format(",{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f}", rate, clock.alpha, r.active ? (r.present[c] - r.newest[c]) * 1000.0 : 0.0,
					clock.periodMs, clock.marginMs, clock.delayMs);
			}
			out.renders += fmt::format(",{:.3f},{:.6f},{:.3f},{:.3f},{:.3f}\n", r.cameraAlpha, r.gameTime, r.eye.x, r.eye.y, r.eye.z);
			last = &r;
		}
		out.firstPerson = "ms,kind,id,x,y,z\n";
		for (const auto& r : firstPerson) {
			static constexpr const char* kKinds[]{ "eye", "sample", "member", "view" };
			out.firstPerson += fmt::format("{:.3f},{},{},{:.3f},{:.3f},{:.3f}\n", ms(r.at - start), kKinds[static_cast<int>(r.kind)], r.id, r.point[0], r.point[1], r.point[2]);
		}
		return out;
	}

	void OnPaced(std::chrono::steady_clock::duration a_wait)
	{
		auto& state = Get();
		if (state.on.load(std::memory_order_relaxed))
			state.paced += Ns(a_wait);
	}

	void OnPublish(const FrameSnapshot& a_snapshot, const RE::NiPoint3& a_player)
	{
		auto& state = Get();
		if (!state.on.load(std::memory_order_acquire)) {
			state.paced = 0;
			return;
		}
		const auto& sample = GameCameraAccess::Sample(a_snapshot);
		UpdateRow row;
		row.published = Ns(a_snapshot.published.time_since_epoch());
		row.captured = sample.timeNs;
		row.paced = std::exchange(state.paced, 0);
		row.snapshot = a_snapshot.id;
		row.gameTime = a_snapshot.gameTime;
		row.gameDelta = a_snapshot.gameDelta;
		row.world = a_snapshot.kind == FrameKind::World;
		row.paused = a_snapshot.menus.paused;
		if (const auto& step = a_snapshot.sim) {
			row.step = step->id;
			row.stepTime = step->time;
			row.stepSeconds = step->seconds;
			row.sealed = step->sealNs;
		}
		row.player = a_player;
		row.camera = sample.view.position;
		Add(state, state.updates, state.updatesDropped, row);
	}

	void OnRender(const FrameSnapshot& a_snapshot, bool a_historyBreak, const RE::NiPoint3& a_eye)
	{
		auto& state = Get();
		if (!state.on.load(std::memory_order_acquire))
			return;
		const auto& frame = PresentationClock::Current();
		RenderRow row;
		row.at = Now();
		row.snapshot = a_snapshot.id;
		row.epoch = frame.epoch;
		row.active = frame.active;
		row.historyBreak = a_historyBreak;
		row.present = frame.present;
		row.newest = frame.newest;
		row.previous = frame.previous;
		for (std::size_t c = 0; c < kClocks; ++c)
			row.clocks[c] = PresentationClock::GetStats(static_cast<Clock>(c));
		row.gameTime = frame.gameTime;
		row.cameraAlpha = PresentationClock::CameraAlpha();
		row.eye = a_eye;
		Add(state, state.renders, state.rendersDropped, row);
	}

	void OnFirstPerson(FirstPersonKind a_kind, std::uint64_t a_id, const float (&a_point)[3])
	{
		auto& state = Get();
		if (!state.on.load(std::memory_order_acquire))
			return;
		FirstPersonRow row;
		row.at = Now();
		row.id = a_id;
		row.kind = a_kind;
		std::copy(std::begin(a_point), std::end(a_point), row.point);
		Add(state, state.firstPerson, state.firstPersonDropped, row);
	}
}

#endif
