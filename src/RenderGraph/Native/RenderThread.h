#pragma once

#include "RenderGraph/Native/RenderScene.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace Snapshot
{
	struct FrameSnapshot;
}

/**
* @brief Routed game updates (docs/development/render-thread.md). For an update that draws the world, the game thread runs GameFrame in
* place of Main::DrawFrame, and the snapshot carries its FramePayload to the render half. That draws on CS's render thread,
* without Renderer::Lock unless it has to run engine code (volumetric lighting, or an interface drawn inline). It draws the newest
* published snapshot, or the last one again, and never waits for the game.
*
* A producer that must render on its own thread (an unrouted update, a loading screen, a Bink tick) parks the render thread first.
*/
namespace RenderGraph::Engine::Native::RenderThread
{
	/** @brief What a routed update's game frame leaves for its render half. */
	struct FramePayload
	{
		Scene::Prepared prepared;
		bool volumetricLighting = false;  // the console's TVL flags: RenderEffect 0x22 after the world
		std::uint32_t volumetricTarget = 0;
		// The UI could not be recorded alone (a menu that pauses, the map or a book), so the render half calls DrawInterface itself.
		bool interfaceInline = false;
	};

	/** @brief Game thread, after the update's capture. */
	bool Routes(const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief Whether this thread is in a plugin's redirect of DrawFrame's interface call. DrawInterface then returns at once: it is recorded. */
	bool InInterfaceRedirect();

	/** @brief Whether this thread is in GameFrame's call of the menus' PreDisplay, whose draws wait for the render half. */
	bool InPreDisplay();

	/** @brief Game thread, in place of Main::DrawFrame. */
	std::shared_ptr<const FramePayload> GameFrame(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot);

	/** @brief Draws the newest published routed snapshot, or the adopted one again. The calling thread becomes the render owner. */
	void RenderHalf();

	/** @brief The producers' park hooks. */
	void InstallHooks();

	/**
	* @brief Without the Upscaling feature: builds the frame's camera at Renderer::Begin's jitter call. Goes in with the features' own
	* hooks, because the legacy adapters check that call site first.
	*/
	void InstallFrameCamera();
	/** @brief Game thread, at every routed update's end: another plugin's hook on Main::DrawFrame's call of Renderer::End. */
	void RunEndCallHook();

	/** @brief Game thread, at a routed update's end: other plugins' hooks on Renderer::End's timer call, which the render thread doesn't run. */
	void RunEndTimerHooks();

	/** @brief Game thread, after a routed update's publish: starts or wakes the render thread. */
	void OnPublished();

	/**
	* @brief For a producer that renders on its own thread: waits until the render thread has finished its frame, which then stands until the
	* next routed publish. Doesn't keep other producers away. Hold no lock that a render takes.
	*/
	void Park();

	/**
	* @brief Main thread, as the game closes: runs a_work while the render thread stands. A thread that waits for the player in a dialog
	* counts as standing, and does not leave the dialog before a_work returns.
	*/
	void StopForClose(const std::function<void()>& a_work);

	/** @brief Around a dialog that waits for the player, for StopForClose. No-ops off the render thread. */
	void EnterDialog();
	void LeaveDialog();

	/** @brief Whether the render thread exists and is not parked. Any thread. */
	bool Running();

	bool OnRenderThread();

	/**
	* @brief Whether another plugin makes this Present beside the render owner's frame, as PGLite's Apply does per progress frame. It must not
	* end a frame, which would reset the state the render thread draws with. Any thread.
	*/
	bool IsForeignPresent();

	/** @brief Hands a foreign Present's D3D11 draws to the next real present and waits for it, up to a limit, since a parked thread presents nothing. */
	void ServeForeignPresent();

	/** @brief After CS's own wait in the Present hook: moves other plugins' waits before the Present to before the next frame (EndWaitMover). */
	void NotePresentEntered();

	/** @brief After a frame's real present: releases the threads in ServeForeignPresent. */
	void NotePresented();

	/**
	* @brief Game thread, in place of the engine's own resize. Writes the client size where game code reads it, and
	* ApplyWindowResize takes it. A minimized window keeps its size.
	*/
	void NoteWindowResize(RE::BSGraphics::Renderer* a_renderer);

	/** @brief Render owner, at a frame's start: resizes the engine target set and the swap chain to the newest client size noted since the last call. */
	void ApplyWindowResize();

	/** @brief In Renderer::Begin's detour, right after the adoption: a routed render names its payload's DCLF ticket. */
	void OnAdopted();

	/** @brief Game thread, at a publish: a_old will never render. Its DCLF scene fragment goes to a_fresh's ticket when that has none. */
	void Superseded(const Snapshot::FrameSnapshot& a_old, const Snapshot::FrameSnapshot& a_fresh);

	/** @brief The waits in the stats line. */
	enum class Wait : std::uint8_t
	{
		UpdateCap,    // game thread: Snapshot::PaceGameUpdate
		FrameJobs,    // game thread: the UI jobs
		ReflexSleep,  // render thread, before a render's adoption
		RenderLock,   // render thread: Renderer::Lock
		Park,         // a producer: until the render thread stands
		Count
	};

	/** @brief Keeps the longest of each. Any thread. */
	void CountWait(Wait a_wait, std::chrono::steady_clock::duration a_duration);

	/** @brief Whether this thread is inside a routed render half, whose Present belongs to no game update. */
	bool InRoutedRender();

	/** @brief For the snapshot log: updates, renders, repeats and the longest waits since the last line. */
	std::string TakeStatsLine();
}
