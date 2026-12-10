#pragma once

#include "Utils/GameWrites.h"

#include <cstdint>
#include <functional>
#include <string_view>

/**
* @brief The one way CS writes engine and game state. Every write is a catalogued GameWrite (Utils/GameWrites.h) handed to
* Write, which runs it on the main thread at a point where the engine itself writes game state.
*
* The rule: the main thread writes inline only outside Main::Update's render half. From its call of Main::DrawFrame to the
* frame-job wait the frame's jobs run beside the main thread (in guest and D3D11 the Sky job's Sky::Update among them; in every
* mode cell animations and Havok), so a write there races them. The snapshot's DrawFrame hook and the Present hook open a
* BesideJobsScope over that span. The ImGui frame and the render thread (routed native) are never safe either. Where a write is
* not safe, Write queues it, and the main tick (RenderGraph::Engine::MainTick, after the frame-job wait) runs it: a write from a
* render half lands at the end of the same Main::Update, before the next sky and game update; one from the render thread lands at
* the game thread's next main tick.
*
* Setters of engine state call ExpectWritable, which catches a write made from an unsafe place outside Write (fatal in test
* runs). tools/check-game-writes.py flags engine mutators called outside a Write task or a marked setter.
*/
namespace GameThread
{
	/** @brief Main thread, at plugin load. Hooks the main tick; fatal when it cannot. On VR (no main tick) tasks run where queued. */
	void Install();

	/**
	* @brief Any thread. Runs a_task as a_write's row says: queued for the next main tick (kMainTick), or at once where CanWriteNow
	* holds and queued otherwise (kNowOrMainTick). Queued tasks run in queue order; a task that queues more leaves them for the next
	* tick.
	*/
	void Write(GameWrite a_write, std::function<void()> a_task);

	/** @brief Whether this thread is running a queued task now. */
	bool InTask() noexcept;

	/**
	* @brief Whether game state may be written here and now: inside a queued task, or on the main thread outside the ImGui frame and
	* outside a BesideJobsScope (so not in the render half, nor at Present).
	*/
	bool CanWriteNow() noexcept;

	/**
	* @brief Called first by setters of engine or game state. A write from the ImGui frame, the render half or the render thread
	* outside a queued task bypassed Write: it is logged once per a_what, counted in the test report (unsafe_engine_writes), and
	* fatal in test runs. Job threads are not checked: the engine's own calls reach setters there through CS's hooks.
	*/
	void ExpectWritable(std::string_view a_what);

	/** @brief How many writes ExpectWritable caught so far. */
	std::uint64_t UnsafeWrites() noexcept;

	/**
	* @brief Marks the ImGui frame on this thread. While one is open, engine reads count as UI-frame reads in the live-read detector,
	* and writes queue. Nests.
	*/
	class UiFrameScope
	{
	public:
		UiFrameScope() noexcept;
		~UiFrameScope();
		UiFrameScope(const UiFrameScope&) = delete;
		UiFrameScope& operator=(const UiFrameScope&) = delete;
	};

	/**
	* @brief Marks main-thread code that runs while the frame's jobs may run beside it: Main::Update's render half (the snapshot's
	* DrawFrame hook), every Present, and the test runner's steps, which also run at the main tick while the simulation lane's tail can
	* still run. Writes queue there. Nests.
	*/
	class BesideJobsScope
	{
	public:
		BesideJobsScope() noexcept;
		~BesideJobsScope();
		BesideJobsScope(const BesideJobsScope&) = delete;
		BesideJobsScope& operator=(const BesideJobsScope&) = delete;
	};

	/** @brief Whether this thread is inside a UiFrameScope. */
	bool InUiFrame() noexcept;
}
