// The copy group: members, its start at the render-safe barrier, its completion, and its counters.

#include "Snapshot/CopyGroup.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Scheduling/EngineJobs.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

namespace Snapshot::CopyGroup
{
	struct Group
	{
		std::uint64_t id = 0;
		std::uint64_t snapshot = 0;  // the snapshot being built at its Open (0 outside an update)
		bool update = false;         // opened inside Main::Update's call of Main::DrawFrame
		std::uint64_t round = 0;     // the render-safe barrier it waits for, 0 when none
		// One reference for the seal, one for the start, one per member. The last release completes the group.
		std::atomic<std::int64_t> refs{ 2 };
		// Under the lock.
		bool started = false;
		std::vector<std::pair<StartFn, Member>> onStart;
		std::uint32_t renders = 0;
		// Set last by the completion.
		std::atomic<bool> done{ false };
		std::uint64_t openNs = 0, startNs = 0, sealNs = 0;
		std::atomic<std::uint64_t> members{ 0 };
	};

	namespace
	{
		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void AddMax(std::atomic<std::uint64_t>& a_sum, std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			a_sum.fetch_add(a_value, std::memory_order_relaxed);
			for (auto max = a_max.load(std::memory_order_relaxed); a_value > max && !a_max.compare_exchange_weak(max, a_value, std::memory_order_relaxed);) {}
		}

		struct State
		{
			std::mutex lock;
			std::shared_ptr<Group> collecting;              // the group taking members, null after a Seal
			std::shared_ptr<Group> update;                  // the update's group until the update's end joins it
			std::shared_ptr<Group> awaiting;                // the group waiting for its render-safe barrier, until it starts
			std::vector<StartFn> nextStarts;  // members asked for while no group collected
			std::atomic<bool> active{ false };  // an update's group is open or running
			std::uint64_t nextId = 1;
		};
		State& Get()
		{
			static State s;
			return s;
		}

		struct Stats
		{
			std::atomic<std::uint64_t> groups{ 0 }, updateGroups{ 0 }, atOnce{ 0 }, barrierStarts{ 0 }, members{ 0 }, nextGroupMembers{ 0 };
			// Open to start (the barrier's wait, members queued meanwhile), start to completion, seal to completion (what is left of the
			// group after the game side's end). Nanoseconds.
			std::atomic<std::uint64_t> openToStartNs{ 0 }, openToStartMaxNs{ 0 }, startToDoneNs{ 0 }, startToDoneMaxNs{ 0 }, sealToDoneNs{ 0 }, sealToDoneMaxNs{ 0 };
			std::atomic<std::uint64_t> doneAfterSeal{ 0 }, doneAtSeal{ 0 };
			std::atomic<std::uint64_t> joins{ 0 }, joinWaits{ 0 }, joinWaitNs{ 0 }, joinWaitMaxNs{ 0 };
			std::atomic<std::uint64_t> outside{ 0 };
			std::atomic<const char*> outsideFirst{ nullptr };
		};
		Stats stats;




		using Starts = std::vector<std::pair<StartFn, Member>>;

		void RunAll(Starts& a_starts)
		{
			for (auto& [fn, member] : a_starts)
				fn(std::move(member));
			a_starts.clear();
		}

		void Release(const std::shared_ptr<Group>& a_group);

		/** @brief Under the lock: the group starts. Returns its start callbacks, which run outside it, then the start's reference goes. */
		Starts StartLocked(Group& a_group, bool a_atBarrier)
		{
			a_group.started = true;
			a_group.startNs = NowNs();
			AddMax(stats.openToStartNs, stats.openToStartMaxNs, a_group.startNs - a_group.openNs);
			(a_atBarrier ? stats.barrierStarts : stats.atOnce).fetch_add(1, std::memory_order_relaxed);
			return std::exchange(a_group.onStart, {});
		}

		void Started(const std::shared_ptr<Group>& a_group, Starts a_starts)
		{
			if (a_group->snapshot)
				StallProbe::OnLookHop(StallProbe::LookHop::GroupIn, 0.0f, 0.0f, a_group->snapshot);
			RunAll(a_starts);
			Release(a_group);
		}

		void Complete(Group& a_group)
		{
			const auto now = NowNs();
			AddMax(stats.startToDoneNs, stats.startToDoneMaxNs, now - a_group.startNs);
			if (a_group.sealNs && now >= a_group.sealNs) {
				AddMax(stats.sealToDoneNs, stats.sealToDoneMaxNs, now - a_group.sealNs);
				stats.doneAfterSeal.fetch_add(1, std::memory_order_relaxed);
			}
			if (a_group.snapshot)
				StallProbe::OnLookHop(StallProbe::LookHop::GroupOut, 0.0f, 0.0f, a_group.snapshot);
			if (a_group.update)
				Get().active.store(false, std::memory_order_release);
			a_group.done.store(true, std::memory_order_release);
			a_group.done.notify_all();
		}

		void Release(const std::shared_ptr<Group>& a_group)
		{
			if (a_group->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
				Complete(*a_group);
		}

		/** @brief Under the lock: a new group, with the members asked for while none collected. */
		std::shared_ptr<Group> MakeLocked(State& a_s, bool a_update)
		{
			auto group = std::make_shared<Group>();
			group->id = a_s.nextId++;
			group->update = a_update;
			group->openNs = NowNs();
			if (a_update) {
				const auto& building = Snapshot::Building();
				group->snapshot = building ? building->id : 0;
				// The update's list 1 has begun when Main::Update reaches Main::DrawFrame (it waited for its end), so its round is final here.
				// A barrier that already fired, or an update without frame jobs, starts the group at once.
				const auto round = Scheduling::EngineJobs::FrameRounds();
				if (Scheduling::EngineJobs::RenderSafeRounds() < round)
					group->round = round;
				stats.updateGroups.fetch_add(1, std::memory_order_relaxed);
			}
			stats.groups.fetch_add(1, std::memory_order_relaxed);
			for (auto& start : std::exchange(a_s.nextStarts, {}))
				group->onStart.emplace_back(std::move(start), Take(group));
			return group;
		}

		/** @brief The barrier's callback, on the host thread that ran list 4's last entry before its shadow-culling wait. */
		void OnRenderSafe(std::uint64_t a_round) noexcept
		{
			auto& s = Get();
			std::shared_ptr<Group> group;
			Starts starts;
			{
				std::scoped_lock lock(s.lock);
				if (!s.awaiting || s.awaiting->round > a_round)
					return;
				group = std::exchange(s.awaiting, nullptr);
				starts = StartLocked(*group, true);
			}
			Started(group, std::move(starts));
		}
	}

	Member Take(const std::shared_ptr<Group>& a_group)
	{
		a_group->refs.fetch_add(1, std::memory_order_relaxed);
		a_group->members.fetch_add(1, std::memory_order_relaxed);
		Member member;
		member.group = a_group;
		return member;
	}

	Member& Member::operator=(Member&& a_other) noexcept
	{
		if (this != &a_other) {
			Release();
			group = std::move(a_other.group);
		}
		return *this;
	}

	void Member::Release()
	{
		if (auto held = std::exchange(group, nullptr))
			CopyGroup::Release(held);
	}

	void Install()
	{
		Scheduling::EngineJobs::SetRenderSafeCallback(&OnRenderSafe);
		logger::info("[Snapshot] copy group: CS's engine reads run in one group per update, from the render-safe barrier to the group's end");
	}

	void Open()
	{
		auto& s = Get();
		const bool update = Snapshot::InGameUpdate();
		std::shared_ptr<Group> sealed, started;
		Starts starts;
		{
			std::scoped_lock lock(s.lock);
			// An update's game half seals a group left collecting outside an update (a loading screen's frames).
			if (s.collecting && update && !s.collecting->update)
				sealed = std::exchange(s.collecting, nullptr);
			if (!s.collecting) {
				s.collecting = MakeLocked(s, update);
				if (update) {
					s.update = s.collecting;
					s.active.store(true, std::memory_order_release);
				}
				if (!s.collecting->round) {
					started = s.collecting;
					starts = StartLocked(*started, false);
				} else {
					if (s.awaiting)
						::RenderGraph::Fatal("copy group", fmt::format("group {} waits for barrier round {} while group {} still waits for round {}", s.collecting->id,
															   s.collecting->round, s.awaiting->id, s.awaiting->round));
					s.awaiting = s.collecting;
				}
			}
		}
		if (started)
			Started(started, std::move(starts));
		if (sealed)
			Release(sealed);
	}

	bool Join(StartFn a_onStart)
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		Member member;
		{
			std::scoped_lock lock(s.lock);
			stats.members.fetch_add(1, std::memory_order_relaxed);
			if (!s.collecting) {
				// No group collects: a render-side member after a Seal. The next group takes it.
				stats.nextGroupMembers.fetch_add(1, std::memory_order_relaxed);
				s.nextStarts.push_back(std::move(a_onStart));
				return false;
			}
			group = s.collecting;
			member = Take(group);
			if (!group->started) {
				group->onStart.emplace_back(std::move(a_onStart), std::move(member));
				return true;
			}
		}
		a_onStart(std::move(member));
		return true;
	}

	void Submit(const char* a_name, std::function<void()> a_job)
	{
		Join([a_name, job = std::move(a_job)](Member a_member) mutable {
			auto held = std::make_shared<Member>(std::move(a_member));
			if (!::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Preparation, a_name, [held, job = std::move(job)]() mutable {
					{
						const MemberScope scope;
						job();
					}
					held->Release();
				}))
				::RenderGraph::Fatal("copy group", fmt::format("the scheduler refused the copy group's member '{}'", a_name));
		});
	}

	void Seal(std::uint32_t a_renders)
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		{
			std::scoped_lock lock(s.lock);
			if (!s.collecting || !s.collecting->update)
				return;
			group = std::exchange(s.collecting, nullptr);
			group->renders = a_renders;
			group->sealNs = NowNs();
		}
		if (group->refs.load(std::memory_order_acquire) == 1)
			stats.doneAtSeal.fetch_add(1, std::memory_order_relaxed);
		Release(group);
	}

	void JoinAtUpdateEnd()
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		{
			std::scoped_lock lock(s.lock);
			if (!s.update || s.collecting == s.update)
				return;
			group = std::exchange(s.update, nullptr);
		}
		stats.joins.fetch_add(1, std::memory_order_relaxed);
		if (group->done.load(std::memory_order_acquire))
			return;
		const auto start = NowNs();
		// A group that does not end in 5 s is logged once with its state: a member never released, or a barrier that never came.
		for (bool logged = false; !group->done.load(std::memory_order_acquire);) {
			bool expected = false;
			::WaitOnAddress(&group->done, &expected, sizeof(expected), logged ? INFINITE : 5000);
			if (!logged && !group->done.load(std::memory_order_acquire)) {
				logged = true;
				bool started = false;
				{
					std::scoped_lock lock(s.lock);
					started = group->started;
				}
				logger::error("[Snapshot] copy group {} (snapshot {}) has not ended after 5 s: started {}, waits for barrier round {} (frame rounds {}, barriers {}), "
							  "{} references left, {} members",
					group->id, group->snapshot, started, group->round, Scheduling::EngineJobs::FrameRounds(), Scheduling::EngineJobs::RenderSafeRounds(),
					group->refs.load(), group->members.load());
			}
		}
		stats.joinWaits.fetch_add(1, std::memory_order_relaxed);
		AddMax(stats.joinWaitNs, stats.joinWaitMaxNs, NowNs() - start);
	}

	void WaitForUpdateGroup()
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		{
			std::scoped_lock lock(s.lock);
			group = s.update;
		}
		if (group)
			group->done.wait(false, std::memory_order_acquire);
	}

	bool Active()
	{
		return Get().active.load(std::memory_order_acquire);
	}

	void NoteOutsideMember(const char* a_site)
	{
		if (stats.outside.fetch_add(1, std::memory_order_relaxed) == 0)
			stats.outsideFirst.store(a_site, std::memory_order_relaxed);
	}

	std::string TakeStatsLine()
	{
		const auto take = [](std::atomic<std::uint64_t>& a_value) { return a_value.exchange(0, std::memory_order_relaxed); };
		const auto groups = take(stats.groups);
		const auto outside = take(stats.outside);
		if (!groups && !outside)
			return {};
		const auto updates = take(stats.updateGroups), atOnce = take(stats.atOnce), barrier = take(stats.barrierStarts);
		const auto members = take(stats.members), next = take(stats.nextGroupMembers);
		const auto started = atOnce + barrier;
		const auto us = [](std::uint64_t a_ns, std::uint64_t a_n) { return a_n ? static_cast<double>(a_ns) / 1000.0 / static_cast<double>(a_n) : 0.0; };
		const auto openToStart = take(stats.openToStartNs), openToStartMax = take(stats.openToStartMaxNs), startToDone = take(stats.startToDoneNs),
				   startToDoneMax = take(stats.startToDoneMaxNs), sealToDone = take(stats.sealToDoneNs), sealToDoneMax = take(stats.sealToDoneMaxNs);
		const auto afterSeal = take(stats.doneAfterSeal), atSeal = take(stats.doneAtSeal);
		const auto joins = take(stats.joins), waits = take(stats.joinWaits), waitNs = take(stats.joinWaitNs), waitMax = take(stats.joinWaitMaxNs);
		const char* first = stats.outsideFirst.exchange(nullptr, std::memory_order_relaxed);
		return fmt::format(
			"[Snapshot] copy group: {} groups ({} in updates), {} started at the render-safe barrier, {} at once; {} members ({} for the next group); open to start {:.0f} us "
			"(max {:.0f}), start to end {:.0f} us (max {:.0f}); {} ended after their seal ({:.0f} us after it, max {:.0f}), {} done at it; update-end joins {}, {} waited "
			"({:.0f} us a wait, max {:.0f}); engine reads outside a member on scene work {}{}",
			groups, updates, barrier, atOnce, members, next, us(openToStart, started), static_cast<double>(openToStartMax) / 1000.0, us(startToDone, groups),
			static_cast<double>(startToDoneMax) / 1000.0, afterSeal, us(sealToDone, afterSeal), static_cast<double>(sealToDoneMax) / 1000.0, atSeal, joins, waits,
			us(waitNs, waits), static_cast<double>(waitMax) / 1000.0, outside, first ? fmt::format(" (first {})", first) : std::string{});
	}
}
