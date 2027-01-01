#pragma once

#include <functional>
#include <string_view>

/**
* @brief The one way CS writes engine and game state: a task handed to Queue or Write.
*
* The main thread may write directly only outside Main::Update's render half. From its call of Main::DrawFrame to the frame-job wait,
* cell animations, Havok and other jobs run beside it, and a write would race them. The ImGui frame and the render thread are never safe.
* Writes from there are queued for the main tick, which comes after the frame-job wait and before the next sky and game update.
* tools/check-engine-access.py finds writes that go around this.
*/
namespace GameThread
{
	/** @brief Main thread, at plugin load. Hooks the main tick; fatal when it cannot. */
	void Install();

	/** @brief What a write does, for whoever reads the call. The text is not kept. */
	struct WriteName
	{
		consteval WriteName(const char*) {}
	};

	/**
	* @brief Any thread. Runs a_task at the next main tick, for writes made from the ImGui frame and the render side.
	* Tasks run in order; what a task queues waits for the tick after.
	*/
	void Queue(WriteName a_what, std::function<void()> a_task);

	/** @brief Any thread. Runs a_task at once where CanWriteNow holds, else as Queue. For writes whose callers run on both sides. */
	void Write(WriteName a_what, std::function<void()> a_task);

	/** @brief Main thread, outside the render half: runs the queued tasks. For the main tick, and before the game frees the forms they may write to. */
	void RunQueued();

	/** @brief Whether game state may be written here and now: in a queued task, or on the main thread outside the ImGui frame and a BesideJobsScope. */
	bool CanWriteNow() noexcept;

	/**
	* @brief Called first by setters of engine or game state. Logs an unsafe write outside a queued task, once per a_what. Job threads are
	* not checked: the engine's own calls reach setters there through CS's hooks.
	*/
	void ExpectWritable(std::string_view a_what);

	/** @brief Marks the ImGui frame on this thread: writes queue, and engine reads are not checked (Snapshot/EngineReads.h). Nests. */
	class UiFrameScope
	{
	public:
		UiFrameScope() noexcept;
		~UiFrameScope();
		UiFrameScope(const UiFrameScope&) = delete;
		UiFrameScope& operator=(const UiFrameScope&) = delete;
	};

	/**
	* @brief Marks main-thread code that the frame's jobs may run beside, so writes queue: Main::Update's render half and every
	* Present. Nests.
	*/
	class BesideJobsScope
	{
	public:
		BesideJobsScope() noexcept;
		~BesideJobsScope();
		BesideJobsScope(const BesideJobsScope&) = delete;
		BesideJobsScope& operator=(const BesideJobsScope&) = delete;
	};

	bool InUiFrame() noexcept;
}
