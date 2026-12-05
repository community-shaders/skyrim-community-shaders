#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

/**
* @brief The copy group: the one place per game update where CS's workers read engine memory
* (docs/development/plans/read-window-elimination.md, Stage A; docs/development/plans/rw-stagea.md).
*
* A group collects members from the game half's start (Open) to the update's game-side end (Seal). It starts at the render-safe
* barrier (Scheduling::EngineJobs: the update's list 3 is done and list 4's entries before its shadow-culling wait have run), or
* at once in an update that runs no frame jobs. Its members run from its start to their end, whole: nothing is refused or owed
* to a later update.
*
* With the simulation publication (Simulation/Publication.h, every runtime where the lane is installed) the members read the
* publication and CS's mirrors, so nothing waits for the group: the update's seal releases the engine's later writers (native:
* SideEffects::AfterGroup, stages 5-9; guest holds nothing), the update's end does not join it, and the structure walks run at the
* lane's sync point (SubmitStructure).
*
* Where the lane is not installed (an unchecked runtime, or Main::Update's sites patched by another plugin) the members read the engine, and
* the group is the gate (Gated in CopyGroup.cpp): its completion releases the engine's later writers (native: stages 5-9, which lists
* 4 from Cell animations to 7 wait for; guest: the engine's own stage 5, held until then), and Main::Update's frame-job wait joins it.
* A group outside Main::Update (a loading screen's frame, a frame of a cell change) starts at once, releases nothing and is sealed by
* the next update's Open.
*
* Members: Join (a member that already has its own dispatch, such as the frame values' sampling job, which starts it from the
* returned callback) and Submit (a Preparation job run at the start). A member asked for while no group collects (the render
* side, after a Seal) joins the next group.
*/
namespace Snapshot::CopyGroup
{
	struct Group;

	/** @brief A member's place in its group: the group does not complete before it is released. Any thread. */
	class Member
	{
	public:
		Member() = default;
		Member(Member&& a_other) noexcept = default;
		Member& operator=(Member&& a_other) noexcept;
		Member(const Member&) = delete;
		Member& operator=(const Member&) = delete;
		~Member() { Release(); }
		/** @brief Ends the member. The last member to end runs the group's completion here. */
		void Release();
		explicit operator bool() const { return group != nullptr; }
		/** @brief The snapshot its group was opened for (0 outside an update or after the release). For the stall probe's parts. */
		std::uint64_t Snapshot() const;

	private:
		friend Member Take(const std::shared_ptr<Group>&);
		std::shared_ptr<Group> group;
	};

	/** @brief A new place in a_group. Internal to the copy group. */
	Member Take(const std::shared_ptr<Group>& a_group);

	/** @brief Runs at the group's start with the member's place, which it hands to the member's job. It must only dispatch, never wait. */
	using StartFn = std::function<void(Member)>;

	/** @brief Main thread, at plugin load, with DCLF's hooks: the barrier's callback and, gated in guest, the stage-5 hold. */
	void Install();

	/** @brief Main thread (or the serving thread's loading screen), at the game half's start: the update's group collects from here. */
	void Open();

	/**
	* @brief Any thread. Joins the collecting group, or the next group when none collects. a_onStart runs once the group has started,
	* on the thread that starts it (at once, on this one, when it has started already). False when no group collected: the next one
	* takes it.
	*/
	bool Join(StartFn a_onStart);

	/** @brief Any thread. Runs a_job once, whole, as a member of the collecting (or next) group: a Preparation job from its start. */
	void Submit(const char* a_name, std::function<void()> a_job);

	/**
	* @brief Any thread. A job that walks the engine's scene structure. With the publication it runs at the lane's next sync point on the
	* main thread, where no lane writer runs (RunAtSyncPoint). In an update where the lane starts no step (a paused game, frozen time, a
	* load) and in a frame outside an update (a loading screen's), Open runs the queued ones as members of its group. Gated it is Submit.
	*/
	void SubmitStructure(const char* a_name, std::function<void()> a_job);

	/** @brief Main thread, at the lane's sync point (the step's jobs done): runs the structure jobs queued since the last one. */
	void RunAtSyncPoint();

	/**
	* @brief Main thread, the update's game-side end, after its renders on this thread (a_renders, 0 for a dropped update): the group
	* takes no more members. Its completion runs when its last member ends, or here when none is left. An update whose game half did
	* not open a group gets an empty one, so its completion still releases the engine.
	*/
	void Seal(std::uint32_t a_renders);

	/**
	* @brief Main thread, after Main::Update's frame-job wait: ends the update's group bookkeeping. Gated, it waits for the group to complete
	* (counted; a frame-job update never waits); with the publication it does not wait.
	*/
	void JoinAtUpdateEnd();

	/**
	* @brief Any thread: sets event a_stage of the main thread's stage set (BSThreadStagesManager +8, set 1). The engine's SetJobTaskEvent
	* sets the calling thread's set, which is set 0 on every thread but the main one.
	*/
	void SignalMainStage(std::uint32_t a_stage);

	/** @brief Any thread. Whether an update's group is open or running: from its Open to its completion. */
	bool Active();

	/** @brief The calling thread's member scopes. */
	inline thread_local std::uint32_t t_memberDepth = 0;

	/** @brief Marks the calling thread as running a member's engine reads. Nested scopes count. */
	class MemberScope
	{
	public:
		MemberScope() { ++t_memberDepth; }
		~MemberScope() { --t_memberDepth; }
		MemberScope(const MemberScope&) = delete;
		MemberScope& operator=(const MemberScope&) = delete;
	};

	/** @brief Whether the calling thread runs a member now. */
	inline bool InMember() { return t_memberDepth != 0; }

	/** @brief Set on threads running DCLF's scene work, whose engine reads must come from members. */
	inline thread_local bool sceneWork = false;

	void NoteOutsideMember(const char* a_site);

	/** @brief Set at install when the simulation publication is on: Touch counts engine reads inside members by site. */
	inline bool g_memberCensus = false;
	/** @brief Counts an engine read inside a member at a_site (a string literal, compared by address). */
	void NoteMemberRead(const char* a_site);

	/** @brief An access to engine memory: counted as a defect when a scene work thread runs no member, and by site inside a member. */
	inline void Touch(const char* a_site)
	{
		if (InMember()) {
			if (g_memberCensus)
				NoteMemberRead(a_site);
		} else if (sceneWork)
			NoteOutsideMember(a_site);
	}

	/** @brief The group's counters since the last call, as one log line. Empty when no group ran. Any thread. */
	std::string TakeStatsLine();
}
