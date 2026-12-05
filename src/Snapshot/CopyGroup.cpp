// The copy group: members, its start at the render-safe barrier, its completion, and its counters.

#include "Snapshot/CopyGroup.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Publication.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/Publication.h"
#include "Snapshot/SideEffects.h"
#include "StallProbe.h"
#include "Testing/Testing.h"
#include "Utils/AtomicStats.h"
#include "RenderGraph/Engine/CodeCheck.h"

#include <array>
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
		bool heldStage5 = false;  // guest, gated: the engine raised stage 5 before the group's end, which raises it
		bool released = false;    // guest, gated: the group's end has run, so stage 5 passes
		// The engine's later writers were released: at its seal, or at the group's end where the gate holds them (Gated).
		std::atomic<bool> engineReleased{ false };
		// Set last by the completion.
		std::atomic<bool> done{ false };
		std::uint64_t openNs = 0, startNs = 0, sealNs = 0;
		std::atomic<std::uint64_t> members{ 0 };
	};

	namespace
	{
		/** @brief Adds a_value to a_sum and raises a_max to it. */
		void AddSumMax(std::atomic<std::uint64_t>& a_sum, std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			a_sum.fetch_add(a_value, std::memory_order_relaxed);
			Util::AtomicMax(a_max, a_value);
		}

		struct State
		{
			std::mutex lock;
			std::shared_ptr<Group> collecting;              // the group taking members, null after a Seal
			std::shared_ptr<Group> update;                  // the update's group until the update's end joins it
			std::shared_ptr<Group> awaiting;                // the group waiting for its render-safe barrier, until it starts
			std::vector<StartFn> nextStarts;  // members asked for while no group collected
			std::atomic<std::uint32_t> active{ 0 };  // update groups open or running (ungated, one can still run beside the next)
			bool sealedInUpdate = false;        // the update's group was sealed: no game half may open one before the update's end
			bool pendingStage5 = false;         // guest, gated: stage 5 held before the update's group was made
			std::uint64_t nextId = 1;
			std::uintptr_t stagesManager = 0;  // BSThreadStagesManager's global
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
			std::atomic<std::uint64_t> stage5Held{ 0 }, stage5Released{ 0 };
			std::atomic<const char*> outsideFirst{ nullptr };
			// Ungated: the engine released at the seal, and update-end joins that found the group still running (not waited).
			std::atomic<std::uint64_t> releasedAtSeal{ 0 }, joinsRunning{ 0 };
			// Engine reads inside members by Touch site (the simulation publication's census).
			static constexpr std::size_t kSites = 32;
			std::array<std::atomic<const char*>, kSites> siteNames{};
			std::array<std::atomic<std::uint64_t>, kSites> siteReads{};
			std::atomic<std::uint64_t> siteOverflow{ 0 };
		};
		Stats stats;

		/**
		* @brief The gate: the engine's later writers wait for the update's group (native: stages 5-9 at its end; guest: stage 5 held), and the
		* update's end joins it. Only where the simulation publication does not run (the lane is not installed: an unchecked runtime, or Main::Update's
		* sites patched by another plugin), since there the members read the engine. With the publication the members read it instead.
		*/
		bool Gated()
		{
			return !Simulation::Publication::Free();
		}

		/** @brief Ungated: the structure jobs waiting for the lane's sync point (SubmitStructure). */
		struct SyncQueue
		{
			struct Job
			{
				const char* name;
				std::function<void()> run;
			};
			std::mutex lock;
			std::vector<Job> jobs;
			// Counters: jobs run at sync points, sync points that ran any, their main-thread time, jobs run as members with no step coming.
			std::atomic<std::uint64_t> ran{ 0 }, points{ 0 }, ns{ 0 }, maxNs{ 0 }, members{ 0 };
		};
		SyncQueue& Sync()
		{
			static auto* queue = new SyncQueue();
			return *queue;
		}

		/**
		* @brief Main thread, at Open: whether the lane steps in no update until this state ends, so no sync point comes. That is a frame
		* outside an update (a loading screen's), a paused game or frozen time, and a load in progress: Lane joins its tail at such a pass
		* and starts no step (Lane's SpecialPass reads the same engine state).
		*/
		bool NoSyncPointComes(bool a_update)
		{
			if (!a_update)
				return true;
			const auto* ui = RE::UI::GetSingleton();
			const auto* main = RE::Main::GetSingleton();
			if (!ui || !main || ui->numPausesGame != 0 || main->GetRuntimeData().freezeTime)
				return true;
			static const auto* loading = reinterpret_cast<const std::uint8_t*>(REL::RelocationID(514186, 400336).address());
			return *loading != 0;
		}

		/** @brief Open, with no sync point coming (NoSyncPointComes): the queued structure jobs run as members of the group. */
		void RunStructureJobsAsMembers()
		{
			auto& q = Sync();
			std::vector<SyncQueue::Job> jobs;
			{
				const std::scoped_lock lock(q.lock);
				if (q.jobs.empty())
					return;
				jobs.swap(q.jobs);
			}
			q.members.fetch_add(jobs.size(), std::memory_order_relaxed);
			for (auto& job : jobs)
				Submit(job.name, std::move(job.run));
		}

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
			a_group.startNs = Util::SteadyNowNs();
			if (a_group.snapshot)
				StallProbe::OnGroupPart(StallProbe::GroupPart::Start, static_cast<std::int64_t>(a_group.startNs), static_cast<std::int64_t>(a_group.startNs),
					a_group.snapshot, a_atBarrier ? 1u : 0u, static_cast<std::uint32_t>(a_group.members.load(std::memory_order_relaxed)));
			AddSumMax(stats.openToStartNs, stats.openToStartMaxNs, a_group.startNs - a_group.openNs);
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

		/** @brief The update's group ended: the engine's later writers may start. */
		void ReleaseEngine(Group& a_group)
		{
			if (a_group.engineReleased.exchange(true, std::memory_order_acq_rel))
				return;
			if (SideEffects::Installed()) {
				SideEffects::AfterGroup();
				return;
			}
			// Guest: the engine's own stage 5, held while the group ran.
			bool held = false;
			{
				auto& s = Get();
				std::scoped_lock lock(s.lock);
				a_group.released = true;
				held = a_group.heldStage5;
			}
			if (held) {
				SignalMainStage(5);
				stats.stage5Released.fetch_add(1, std::memory_order_relaxed);
			}
		}

		void Complete(Group& a_group)
		{
			const auto completeNs = Util::SteadyNowNs();
			// Gated, the group's end releases the engine; ungated, its seal did.
			if (a_group.update)
				ReleaseEngine(a_group);
			const auto now = Util::SteadyNowNs();
			if (a_group.snapshot)
				StallProbe::OnGroupPart(StallProbe::GroupPart::End, static_cast<std::int64_t>(completeNs), static_cast<std::int64_t>(now), a_group.snapshot, 0,
					static_cast<std::uint32_t>(a_group.members.load(std::memory_order_relaxed)));
			AddSumMax(stats.startToDoneNs, stats.startToDoneMaxNs, now - a_group.startNs);
			if (a_group.sealNs && now >= a_group.sealNs) {
				AddSumMax(stats.sealToDoneNs, stats.sealToDoneMaxNs, now - a_group.sealNs);
				stats.doneAfterSeal.fetch_add(1, std::memory_order_relaxed);
			}
			if (a_group.snapshot)
				StallProbe::OnLookHop(StallProbe::LookHop::GroupOut, 0.0f, 0.0f, a_group.snapshot);
			if (a_group.update)
				Get().active.fetch_sub(1, std::memory_order_acq_rel);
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
			group->openNs = Util::SteadyNowNs();
			if (a_update) {
				if (a_s.sealedInUpdate)
					::RenderGraph::Fatal("copy group", "a game half opened a copy group after the update's group was sealed");
				group->heldStage5 = std::exchange(a_s.pendingStage5, false);
				a_s.update = group;
				a_s.active.fetch_add(1, std::memory_order_acq_rel);
				const auto& building = Snapshot::Building();
				group->snapshot = building ? building->id : 0;
				// The update's list 1 has begun when Main::Update reaches Main::DrawFrame (it waited for its end), so its round is final here.
				// A barrier that already fired, or an update without frame jobs, starts the group at once.
				const auto round = Scheduling::EngineJobs::FrameRounds();
				if (Scheduling::EngineJobs::RenderSafeRounds() < round)
					group->round = round;
				stats.updateGroups.fetch_add(1, std::memory_order_relaxed);
				if (group->snapshot)
					StallProbe::OnGroupPart(StallProbe::GroupPart::Open, static_cast<std::int64_t>(group->openNs), static_cast<std::int64_t>(group->openNs), group->snapshot,
						static_cast<std::uint32_t>(group->round), static_cast<std::uint32_t>(group->id));
			}
			stats.groups.fetch_add(1, std::memory_order_relaxed);
			for (auto& start : std::exchange(a_s.nextStarts, {}))
				group->onStart.emplace_back(std::move(start), Take(group));
			return group;
		}

		/** @brief Under the lock: a new group starts at once (true: its starts are in a_starts) or waits for its barrier. */
		bool StartOrAwaitLocked(State& a_s, const std::shared_ptr<Group>& a_group, Starts& a_starts)
		{
			if (!a_group->round) {
				a_starts = StartLocked(*a_group, false);
				return true;
			}
			if (a_s.awaiting)
				::RenderGraph::Fatal("copy group", fmt::format("group {} waits for barrier round {} while group {} still waits for round {}", a_group->id, a_group->round,
													   a_s.awaiting->id, a_s.awaiting->round));
			a_s.awaiting = a_group;
			return false;
		}

		/** @brief Guest, gated: holds the engine's stage 5 on the main thread inside an update until the update's group ends. Under the lock. */
		bool HoldStage5Locked(State& a_s)
		{
			if (!Snapshot::InGameUpdate() || !Gated())
				return false;
			if (a_s.update)
				return a_s.update->released ? false : (a_s.update->heldStage5 = true);
			// Before the update's game half made its group: the group takes the hold.
			return a_s.sealedInUpdate ? false : (a_s.pendingStage5 = true);
		}

		/** @brief SetJobTaskEvent (SE 68165, AE 69514) in guest. */
		struct GuestStageEvent
		{
			static void thunk(std::uint32_t a_stage)
			{
				if (a_stage == 5 && ::FrameAnchors::IsMainThread()) {
					auto& s = Get();
					std::scoped_lock lock(s.lock);
					if (HoldStage5Locked(s)) {
						stats.stage5Held.fetch_add(1, std::memory_order_relaxed);
						return;
					}
				}
				func(a_stage);
				if (a_stage >= 5 && a_stage <= 9)
					StallProbe::OnLookHop(StallProbe::LookHop::Stage, static_cast<float>(a_stage));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief BSThreadStagesManager's global, from WaitForJobTask (SE 68167, AE 69516): mov rax,[rip+manager]; mov r8d,ecx;
		* mov rcx,[rax+8]; mov rcx,[rcx+r8*8]; test rcx,rcx. Fatal unless those are its bytes.
		*/
		std::uintptr_t FindStagesManager()
		{
			const auto wait = REL::RelocationID(68167, 69516).address();
			static constexpr std::uint8_t kHead[] = { 0x48, 0x8B, 0x05 };
			static constexpr std::uint8_t kTail[] = { 0x44, 0x8B, 0xC1, 0x48, 0x8B, 0x48, 0x08, 0x4A, 0x8B, 0x0C, 0xC1, 0x48, 0x85, 0xC9 };
			::RenderGraph::Engine::CodeCheck::RequireBytes("copy group", "WaitForJobTask's head", wait, kHead);
			::RenderGraph::Engine::CodeCheck::RequireBytes("copy group", "WaitForJobTask's stage lookup", wait + 7, kTail);
			return wait + 7 + *reinterpret_cast<const std::int32_t*>(wait + 3);
		}

		/** @brief The barrier's callback, on the host thread that ran list 4's last entry before its shadow-culling wait. */
		void OnRenderSafe(std::uint64_t a_round) noexcept
		{
			auto& s = Get();
			if (StallProbe::On()) {
				const auto now = StallProbe::ClockNs();
				StallProbe::OnGroupPart(StallProbe::GroupPart::Barrier, now, now, 0, static_cast<std::uint32_t>(a_round));
			}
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

	std::uint64_t Member::Snapshot() const
	{
		return group ? group->snapshot : 0;
	}

	void Member::Release()
	{
		if (auto held = std::exchange(group, nullptr))
			CopyGroup::Release(held);
	}

	void Install()
	{
		auto& s = Get();
		s.stagesManager = FindStagesManager();
		Scheduling::EngineJobs::SetRenderSafeCallback(&OnRenderSafe);
		g_memberCensus = !Gated();
		// The census of the last lines' updates, at the run's end.
		if (g_memberCensus)
			::Testing::RegisterExitReport([] {
				if (const auto line = TakeStatsLine(); !line.empty())
					logger::info("{}", line);
			});
		// Gated, native's side effects signal stages 5-9 at the group's end (SideEffects, which detours SetJobTaskEvent there), and guest's
		// engine raises stage 5 itself inside Main::Draw, held until the group ends. Ungated, both come at the seal and guest holds nothing.
		if (Gated() && !RenderGraph::Engine::Native::Requested()) {
			// mov edx,[rip+tlsIndex]; mov rax,gs:[0x58]: the bytes the detour replaces, on SE and AE.
			const auto site = REL::RelocationID(68165, 69514).address();
			static constexpr std::uint8_t kHead[] = { 0x8B, 0x15 };
			static constexpr std::uint8_t kTls[] = { 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00 };
			::RenderGraph::Engine::CodeCheck::RequireBytes("copy group", "SetJobTaskEvent's head", site, kHead);
			::RenderGraph::Engine::CodeCheck::RequireBytes("copy group", "SetJobTaskEvent's TLS read", site + 6, kTls);
			stl::detour_thunk<GuestStageEvent>(site);
			if (!GuestStageEvent::func.address())
				::RenderGraph::Fatal("copy group", "SetJobTaskEvent could not be detoured");
		}
		if (Gated())
			logger::info("[Snapshot] copy group: gated (no simulation publication): CS's engine reads run in one group per update, from the render-safe barrier to "
						 "the group's end, which {}",
				RenderGraph::Engine::Native::Requested() ? "signals stages 5-9 (native)" : "releases the engine's held stage 5 (guest)");
		else
			logger::info("[Snapshot] copy group: its members read the simulation publication; the engine is released at the capture's end and nothing waits for the group");
	}

	void SignalMainStage(std::uint32_t a_stage)
	{
		const auto manager = *reinterpret_cast<const std::uintptr_t*>(Get().stagesManager);
		const auto* sets = manager ? *reinterpret_cast<const std::uintptr_t* const*>(manager + 8) : nullptr;
		const auto set = sets ? sets[1] : 0;
		const auto* events = set ? *reinterpret_cast<const HANDLE* const*>(set) : nullptr;
		if (!events || !::SetEvent(events[a_stage]))
			::RenderGraph::Fatal("copy group", fmt::format("stage event {} of the main thread's set could not be set ({})", a_stage, ::GetLastError()));
		StallProbe::OnLookHop(StallProbe::LookHop::Stage, static_cast<float>(a_stage));
	}

	void Open()
	{
		auto& s = Get();
		const bool update = Snapshot::InGameUpdate();
		std::shared_ptr<Group> sealed, started;
		Starts starts;
		if (!Gated() && NoSyncPointComes(update))
			RunStructureJobsAsMembers();
		{
			std::scoped_lock lock(s.lock);
			// An update's game half seals a group left collecting outside an update (a loading screen's frames).
			if (s.collecting && update && !s.collecting->update)
				sealed = std::exchange(s.collecting, nullptr);
			if (!s.collecting) {
				s.collecting = MakeLocked(s, update);
				if (StartOrAwaitLocked(s, s.collecting, starts))
					started = s.collecting;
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
			const auto snapshot = StallProbe::On() ? held->Snapshot() : 0;
			const auto dispatchNs = snapshot ? StallProbe::ClockNs() : 0;
			if (!::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Preparation, a_name, [a_name, held, snapshot, dispatchNs, job = std::move(job)]() mutable {
					{
						const MemberScope scope;
						const auto begin = snapshot ? StallProbe::ClockNs() : 0;
						const auto cycles = snapshot ? StallProbe::ThreadCycles() : 0;
						job();
						if (snapshot)
							StallProbe::OnGroupPart(StallProbe::GroupPart::Member, begin, StallProbe::ClockNs(), snapshot,
								static_cast<std::uint32_t>((begin - dispatchNs) / 1000), 0, a_name, StallProbe::ThreadCycles() - cycles);
					}
					held->Release();
				}))
				::RenderGraph::Fatal("copy group", fmt::format("the scheduler refused the copy group's member '{}'", a_name));
		});
	}

	void SubmitStructure(const char* a_name, std::function<void()> a_job)
	{
		if (Gated()) {
			Submit(a_name, std::move(a_job));
			return;
		}
		auto& q = Sync();
		const std::scoped_lock lock(q.lock);
		q.jobs.push_back({ a_name, std::move(a_job) });
	}

	void RunAtSyncPoint()
	{
		auto& q = Sync();
		std::vector<SyncQueue::Job> jobs;
		{
			const std::scoped_lock lock(q.lock);
			jobs.swap(q.jobs);
		}
		if (jobs.empty())
			return;
		const auto start = Util::SteadyNowNs();
		for (auto& job : jobs)
			job.run();
		q.ran.fetch_add(jobs.size(), std::memory_order_relaxed);
		q.points.fetch_add(1, std::memory_order_relaxed);
		AddSumMax(q.ns, q.maxNs, Util::SteadyNowNs() - start);
	}

	void Seal(std::uint32_t a_renders)
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		Starts starts;
		bool started = false;
		{
			std::scoped_lock lock(s.lock);
			if (s.sealedInUpdate)
				::RenderGraph::Fatal("copy group", "an update sealed its copy group twice");
			if (s.collecting && s.collecting->update) {
				group = std::exchange(s.collecting, nullptr);
			} else {
				// No game half opened one this update (DCLF made no ticket): an empty group, so the engine is still released after the barrier.
				group = MakeLocked(s, true);
				started = StartOrAwaitLocked(s, group, starts);
			}
			s.sealedInUpdate = true;
			group->sealNs = Util::SteadyNowNs();
		}
		if (group->snapshot)
			StallProbe::OnGroupPart(StallProbe::GroupPart::Seal, static_cast<std::int64_t>(group->sealNs), static_cast<std::int64_t>(group->sealNs), group->snapshot, a_renders);
		if (started)
			Started(group, std::move(starts));
		if (group->refs.load(std::memory_order_acquire) == 1)
			stats.doneAtSeal.fetch_add(1, std::memory_order_relaxed);
		// Ungated: the engine's later writers start at the capture's end (the update's game-side end, here), not at the group's end.
		if (!Gated() && group->update) {
			ReleaseEngine(*group);
			stats.releasedAtSeal.fetch_add(1, std::memory_order_relaxed);
		}
		Release(group);
	}

	void JoinAtUpdateEnd()
	{
		auto& s = Get();
		std::shared_ptr<Group> group;
		{
			std::scoped_lock lock(s.lock);
			s.sealedInUpdate = false;
			if (!s.update)
				return;
			if (s.collecting == s.update)
				::RenderGraph::Fatal("copy group", "the update ended with its copy group unsealed");
			group = std::exchange(s.update, nullptr);
		}
		stats.joins.fetch_add(1, std::memory_order_relaxed);
		if (group->done.load(std::memory_order_acquire))
			return;
		if (!Gated()) {
			stats.joinsRunning.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto start = Util::SteadyNowNs();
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
		AddSumMax(stats.joinWaitNs, stats.joinWaitMaxNs, Util::SteadyNowNs() - start);
	}

	bool Active()
	{
		return Get().active.load(std::memory_order_acquire) != 0;
	}

	void NoteMemberRead(const char* a_site)
	{
		for (std::size_t i = 0; i < Stats::kSites; ++i) {
			const char* name = stats.siteNames[i].load(std::memory_order_acquire);
			if (!name && stats.siteNames[i].compare_exchange_strong(name, a_site, std::memory_order_acq_rel))
				name = a_site;
			if (name == a_site) {
				stats.siteReads[i].fetch_add(1, std::memory_order_relaxed);
				return;
			}
		}
		stats.siteOverflow.fetch_add(1, std::memory_order_relaxed);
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
		const auto held = take(stats.stage5Held), released = take(stats.stage5Released);
		std::string census;
		if (g_memberCensus) {
			for (std::size_t i = 0; i < Stats::kSites; ++i)
				if (const char* name = stats.siteNames[i].load(std::memory_order_acquire))
					if (const auto reads = take(stats.siteReads[i]))
						census += fmt::format("{}{} {}", census.empty() ? "" : ", ", name, reads);
			census = fmt::format("; engine reads in members by site: {}{}", census.empty() ? std::string("none") : census,
				stats.siteOverflow.load(std::memory_order_relaxed) ? fmt::format(" (+{} at sites past the table)", take(stats.siteOverflow)) : std::string{});
		}
		if (!Gated()) {
			auto& q = Sync();
			const auto points = take(q.points);
			census += fmt::format("; ungated: engine released at the seal {} times, {} update-end joins found the group running (not waited); structure jobs: {} at {} sync "
								  "points ({:.1f} us a point on the main thread, max {:.1f}), {} run as members (paused, loading or outside an update)",
				take(stats.releasedAtSeal), take(stats.joinsRunning), take(q.ran), points, us(take(q.ns), points), static_cast<double>(take(q.maxNs)) / 1000.0,
				take(q.members));
		}
		return fmt::format(
			"[Snapshot] copy group: {} groups ({} in updates), {} started at the render-safe barrier, {} at once; {} members ({} for the next group); open to start {:.0f} us "
			"(max {:.0f}), start to end {:.0f} us (max {:.0f}); {} ended after their seal ({:.0f} us after it, max {:.0f}), {} done at it; update-end joins {}, {} waited "
			"({:.0f} us a wait, max {:.0f}); guest's stage 5 held {}, released {}; engine reads outside a member on scene work {}{}",
			groups, updates, barrier, atOnce, members, next, us(openToStart, started), static_cast<double>(openToStartMax) / 1000.0, us(startToDone, groups),
			static_cast<double>(startToDoneMax) / 1000.0, afterSeal, us(sealToDone, afterSeal), static_cast<double>(sealToDoneMax) / 1000.0, atSeal, joins, waits,
			us(waitNs, waits), static_cast<double>(waitMax) / 1000.0, held, released, outside, first ? fmt::format(" (first {})", first) : std::string{}) + census;
	}
}
