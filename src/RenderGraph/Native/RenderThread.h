#pragma once

#include "RenderGraph/Native/RenderScene.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace Snapshot
{
	struct FrameSnapshot;
}

/**
* @brief Native's routed game updates and their render half.
*
* A routed update (one that draws the world to the screen, also under a menu that pauses or the map) does not call Main::DrawFrame.
* The game thread runs CS's game frame in its place (GameFrame): DrawFrame's game items in its order (the menus' PreDisplay, the
* WorldPtToScreenPt3 camera, the driver's game half between the scrap heap's mark and release, the volumetric lighting flag, the frame
* jobs, the UI recorded without render state, the save screenshot request, the scene graph's and the render passes' upkeep), and hands
* the render half a FramePayload, which the snapshot carries. The render half (RenderHalf) draws it from the payload alone: Begin's CS
* part (adoption and frame start) and the part of its body a routed render needs, DCLF's render half from the payload's ticket and the
* driver's render half, the UI point's replay and Renderer::End (CS's Present hook: the render side's frame end only), all without
* Renderer::Lock. Only a render that runs engine code (volumetric lighting, the interface drawn inline) takes the lock, around the
* engine's Begin body and around that code and End. A window resize runs no engine code (ApplyWindowResize). A repeated render draws
* the same payload again.
*
* The render half runs on CS's render thread, created at the first routed update's publish. Its loop renders the newest published
* snapshot, or the adopted one again when none is new, and never waits for the game. A producer that must render on its own thread
* (Main::DrawFrame for an unrouted update or a frame outside Main::Update, the loading screen's serving loop, a Bink tick, a routed
* update whose interface the render half must draw on the producer) parks the render thread first: it finishes its frame and stops.
* That wait, at a route change, is the only one between the threads. The next routed update's publish wakes it.
*/
namespace RenderGraph::Engine::Native::RenderThread
{
	/** @brief What a routed update's game frame leaves for its render half. Values only (and the driver's handed objects). */
	struct FramePayload
	{
		Scene::Prepared prepared;         // the driver's game half
		bool volumetricLighting = false;  // the console's TVL flags: RenderEffect 0x22 after the world
		std::uint32_t volumetricTarget = 0;
		// The UI could not be recorded alone (a menu that pauses, the map or a book is open): the render half calls DrawInterface itself,
		// on the render owner, where Main::DrawFrame called it.
		bool interfaceInline = false;
	};

	/**
	* @brief Game thread, after the update's capture: whether native routes this update (design 3.1). False outside native mode.
	*/
	bool Routes(const Snapshot::FrameSnapshot& a_snapshot);

	/**
	* @brief Whether the calling thread is inside GameFrame's call of another plugin's redirect of DrawFrame's interface call. The
	* interface is recorded already, so DrawInterface returns at once (Scaleform's DrawInterface hook).
	*/
	bool InInterfaceRedirect();

	/** @brief Whether the calling thread is inside GameFrame's call of the menus' PreDisplay, whose draws wait for the render half. */
	bool InPreDisplay();

	/** @brief Game thread: CS's game frame in place of Main::DrawFrame, for a routed update. Returns its render half's payload. */
	std::shared_ptr<const FramePayload> GameFrame(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot);

	/**
	* @brief The render half of the newest published routed snapshot (adopted at its Begin), or of the adopted one again. Renders on the
	* calling thread, which becomes the render owner at its Begin.
	*/
	void RenderHalf();

	/** @brief Native only: the producers' park hooks (Main::DrawFrame's entry). Snapshot::InstallHooks calls it. */
	void InstallHooks();

	/**
	* @brief Native without the Upscaling feature: builds the render frame's camera at Renderer::Begin's jitter call. Goes in with the
	* features' own hooks, because the legacy adapters check that call site first.
	*/
	void InstallFrameCamera();
	/** @brief Game thread, at every routed update's end: another plugin's hook on Main::DrawFrame's call of Renderer::End. */
	void RunEndCallHook();

	/**
	 * @brief Game thread, at a routed update's end that the render thread renders: other plugins' hooks on Renderer::End's timer call,
	 * which the render thread's End does not run (where Main::DrawFrame would have called End).
	 */
	void RunPresentHooks();

	/**
	* @brief Game thread, after a routed update's publish: starts the render thread at the first, wakes it when parked. The render thread
	* renders the published snapshot from then on.
	*/
	void OnPublished();

	/** @brief The producer that parks the render thread, counted by kind in the stats line. */
	enum class ParkReason : std::uint8_t
	{
		DrawFrame,         // Main::DrawFrame
		LoadingScreen,     // the loading screen's serving loop
		MovieTick,         // a Bink tick
		Interface,         // a routed update whose interface the producer draws
		UnrenderedUpdate,  // an update the render thread does not render
		Count
	};

	/**
	* @brief A producer that renders on its own thread: the render thread finishes its frame and stops until the next routed publish.
	* Returns at once on the render thread, before it exists, or while parked. a_reason names the producer for the counts.
	*/
	void Park(ParkReason a_reason);

	/** @brief Whether the render thread exists and is not parked: the game thread's update-rate cap applies. Any thread. */
	bool Running();

	/** @brief Whether the calling thread is CS's render thread. */
	bool OnRenderThread();

	/**
	* @brief Native, at a Present: whether another plugin made it beside the frame the render owner draws. PGLite's Apply does, once per
	* progress frame, from its redirect of DrawFrame's interface call. It ends no frame: a frame end there would reset the state the
	* render thread is drawing with. Any thread.
	*/
	bool IsForeignPresent();

	/**
	* @brief A foreign Present in place of the frame end: the calling thread's D3D11 draws go to the next real present, which this waits
	* for, so a plugin's loop runs at the render thread's pace. The wait is bounded, as a parked render thread presents nothing. Lockstep has
	* no render thread, so it does not wait.
	*/
	void ServeForeignPresent();

	/**
	 * @brief The Present hook's entry, after CS's own wait there: the time since the render thread entered Renderer::End is what other
	 * plugins waited before the Present, and moves to before the next frame (EndWaitMover). Nothing on other threads.
	 */
	void NotePresentEntered();

	/** @brief The Present hook, after a frame's real present: releases the threads in ServeForeignPresent. */
	void NotePresented();

	/**
	* @brief Game thread, the engine's WindowProc asking for a resize (Hooks.cpp). Native never runs the engine's resize. This takes the
	* window's client size, writes what game code reads of it (the render target manager's screen size) and puts the size in the next
	* snapshot (Events::windowSize). A minimized window (an empty client area) keeps its size.
	*/
	void NoteWindowResize(RE::BSGraphics::Renderer* a_renderer);

	/**
	* @brief Render owner, at the frame start that adopts a snapshot's resize event (Frame::Driver::StartRendererFrame): the render side
	* of the engine's resize, with CS's own resources. The engine target set takes the new size (Targets::Resize; the next revision makes
	* the versions) and the swap chain follows. Nothing at the size the set already has. No engine code and no Renderer::Lock.
	*/
	void ApplyWindowResize(std::uint32_t a_width, std::uint32_t a_height);

	/** @brief Renderer::Begin's detour, right after the adoption: a routed render names its payload's DCLF ticket. */
	void OnAdopted();

	/**
	 * @brief Game thread, at a publish: a_old (dropped by the cadence, or replaced before a render took it) is never rendered. Its DCLF
	 * scene fragment goes on in a_fresh's ticket when that one took none.
	 */
	void Superseded(const Snapshot::FrameSnapshot& a_old, const Snapshot::FrameSnapshot& a_fresh);

	/** @brief The waits the stats line totals: the game thread's and the render thread's, by what they wait on. */
	enum class Wait : std::uint8_t
	{
		UpdateCap,    // game thread: the update-rate cap (Snapshot::PaceGameUpdate)
		FrameJobs,    // game thread: the game frame's wait for the UI jobs
		ReflexSleep,  // render thread: Reflex's sleep before a render's adoption (the input poll's without the render thread)
		RenderLock,   // render thread: taking Renderer::Lock
		Count
	};

	/** @brief Adds a_duration to a_wait's total for the stats line. Any thread. */
	void CountWait(Wait a_wait, std::chrono::steady_clock::duration a_duration);

	/** @brief Whether this thread is inside a routed render half: its Present belongs to no game update. */
	bool InRoutedRender();

	/**
	* @brief One line for the snapshot log, since the last line: routed and unrouted updates, inline interfaces, parks; renders of fresh
	* and repeated snapshots, the time from a snapshot's publish to its first render's adoption and end; each thread's waits. Empty
	* outside native.
	*/
	std::string TakeStatsLine();
}
