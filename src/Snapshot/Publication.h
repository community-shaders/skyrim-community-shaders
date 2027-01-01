#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <cstdint>
#include <memory>
#include <source_location>

/**
 * @brief Publication and adoption of frame snapshots (FrameSnapshot.h).
 *
 * The main thread publishes a game update's snapshot at Main::Update's call of Main::DrawFrame. Any other frame (a loading screen, a movie, the main menu)
 * publishes a frame-only one at its Begin. The two never overlap: the serving thread renders only while the main thread waits in the load coordinator, and
 * the startup logo plays before Main::Update first runs.
 *
 * The thread that renders adopts at its frame start. Native's render thread does so without Renderer::Lock, so every other producer parks it before its own
 * Begin.
 */
namespace Snapshot
{
	using CaptureFn = void (*)(Builder& a_builder);

	/** @brief At load (PostPostLoad). Captures run in registration order. */
	void RegisterCapture(CaptureFn a_capture);

	/**
	 * @brief At load (PostPostLoad), for the frames before the first game update. a_capture runs on the frame's thread, so it may read only what its frame
	 * reads.
	 */
	void RegisterFirstFramesCapture(CaptureFn a_capture);

	/** @brief Main thread, once per game update, after its call of Main::DrawFrame and the frame-job wait. */
	using UpdateEndFn = void (*)(const FrameSnapshot& a_snapshot);

	void RegisterUpdateEnd(UpdateEndFn a_fn);

	void InstallHooks();

	enum class FrameSource : std::uint8_t
	{
		MainThread,     // outside Main::Update's call of Main::DrawFrame
		LoadingScreen,  // the serving thread's loop (SE 38085, AE 39039)
		Movie,          // BSMoviePlayer::Tick (SE 87890, AE 90259), any thread
	};

	/** @brief Publishes the last snapshot's world data with this frame's kind, menus and events. Renderer::Begin, before Adopt. */
	void CaptureFrame(FrameSource a_source);

	/** @brief Takes the newest published snapshot, if one is new. Renderer::Begin, on the thread that renders. */
	void Adopt();

	/**
	 * @brief Null before the first adoption. Render owner. A read from another thread races the render thread's adoption, and each such call site is logged
	 * once.
	 */
	const std::shared_ptr<const FrameSnapshot>& Current(std::source_location a_where = std::source_location::current());

	/** @brief Null before the first adoption or when the feature captured none. Render owner. */
	template <FeatureBlock T>
	const T* CurrentBlock(std::source_location a_where = std::source_location::current())
	{
		const auto& snapshot = Current(a_where);
		return snapshot ? snapshot->Block<T>() : nullptr;
	}

	/** @brief True once a snapshot, for state that must hold on a repeat. Render owner. */
	inline bool Advanced(UpdateTick& a_last)
	{
		const auto& snapshot = Current();
		if (!snapshot || UpdateTick{ snapshot->id } == a_last)
			return false;
		a_last = { snapshot->id };
		return true;
	}

	/**
	 * @brief The snapshot's events.gameDelta at the first call for it, else 0. For world state; visible motion steps by PresentationClock::StepGameTime.
	 * Render owner.
	 */
	inline float StepOnce(UpdateTick& a_last) { return Advanced(a_last) ? Current()->events.gameDelta : 0.0f; }

	/** @brief 0 before the first. Any thread. */
	std::uint64_t CurrentId();

	/** @brief The newest game update's snapshot, never a frame-only one. Null before the first. Game thread. */
	const std::shared_ptr<const FrameSnapshot>& Building();

	struct RenderIdentity
	{
		std::uint64_t frame = 0;              // RenderGraph::FrameClock::BeginFrame
		float delta = 0.0f;                   // wall-clock seconds since the last adoption point
		bool repeat = false;                  // renders the previous frame's snapshot again
		std::uint32_t rendersOfSnapshot = 0;  // of Current(), this one included
		std::uint64_t adoptions = 0;          // of new snapshots so far

		RenderTick Tick() const { return { frame }; }
	};

	const RenderIdentity& Render();

	/** @brief The time step of visual-only animation: wall-clock, also on repeats, and 0 while the snapshot is paused. Render owner. */
	float VisualDelta();

	/** @brief The game time world state steps by. 0 on a repeat, and what replaced snapshots held is added. Render owner. */
	float GameStep();

	/** @brief Whether temporal histories break in this frame: a cut, a teleport or a load, on the snapshot's first render. Render owner. */
	bool HistoryBreak();

	/** @brief Whether this thread is inside Main::Update's call of Main::DrawFrame. */
	bool InGameUpdate();

	/** @brief Whether an update is between its capture and its game-side end. Any thread. */
	bool GameHalfRuns();

	/** @brief 0 before the first. Any thread. */
	std::uint64_t LastGameId();

	/** @brief Waits for the update-rate cap's next slot (State::updateRateCap). Game thread, after a routed update's publish. */
	void PaceGameUpdate();

	void OnLoadingScreen(bool a_active);

	/** @brief The loading screens begun this session. Any thread. */
	std::uint64_t LoadEpoch();

	/**
	 * @brief Whether the world is drawn live although an open menu freezes the background. Asked on the main thread at each capture. WorldKeptLive keeps
	 * the answer, so a frame's snapshot and Main::DrawFrame agree on it.
	 */
	using KeepWorldLiveFn = bool (*)();
	void RegisterKeepWorldLive(KeepWorldLiveFn a_fn);
	/** @brief Main thread. */
	bool WorldKeptLive();
}
