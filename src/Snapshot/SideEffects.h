#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <cstdint>
#include <string>

/**
* @brief The engine render half's side effects that game code reads, produced by CS on the game thread in native mode
* (docs/development/plans/render-side-effects.md, decisions 9-14 in render-thread-decisions.md).
*
* Native only. Guest and D3D11 keep the engine's writes. In native the engine's own writes are turned off where that is
* safe, so each value has one producer, and the cadence test mode's skipped updates get the same values as rendered ones.
*
* - S1: render stages 5 to 9 of the main thread's set are signalled at the update's copy group's seal, the capture's end (or at
*   the group's end where it gates, Snapshot/CopyGroup.h), not inside the render half. "The group's end" below means that point.
* - S2: gFrameCounter (State+0x4C) moves once per game update, at the group's end, not in Renderer::End.
* - S4: the main thread's render-unsafe bit is cleared at the group's end, not after the world draw.
* - S5: the fade enable globals come back on 20 world updates after a teleport, counted here, not in Main::Draw.
* - S6: the actor pre-cull (kNotVisible, Actor+0x27C) is decided by a CPU frustum test here; the engine's culler is skipped.
* - S7: kAccumulated for the animated references' roots DCLF has no verdict for, from a CPU frustum test, written at the group's
*   end so the next update's animation jobs read it, after the group's fade seeds.
* - S8: the fade step the main camera's cull gave those roots in view (BSFadeNode::OnVisible's fade part), once per update.
* - The main camera's list culls (DrawWorld_BuildSceneLists, the list accumulation jobs, FirstPersonCulling, the list clears)
*   are not run: S7, S8 and DCLF produce what game code read of them.
* - S12/S13: the stealth light level's light membership (Snapshot/StealthLights.h).
* - S17: queued decal occlusion tests are answered "visible" here; the pending array is cleared before the render half.
* - The post-render list's Sky, Shared particles and Update grass jobs run on the main thread after the frame-job wait, once per
*   main iteration (AtFrameJobsJoined); on job threads they only count.
* - The current camera (414580), which the depth-of-field modifier instances read, is the world camera after the render half.
* - CS's own per-update engine writes, after the capture (guest makes them at each frame's end, State::Reset): the LOD blend ring
*   (LODBlendRingFix), the sun's light mask bits (SunShadowMaskFix), the character light (Subsurface Scattering's settings),
*   ApplyReflections kept off and bEnableImprovedSnow kept false.
*/
namespace Snapshot::SideEffects
{
	/** @brief Native only: turns off the engine's writes listed above. Called by Snapshot::InstallHooks. */
	void InstallHooks();

	/** @brief Whether the hooks are installed: native mode. Any thread, after Hooks::Install. */
	bool Installed();

	/** @brief What a main iteration's side effects need from it, so they can run without a snapshot. */
	struct Iteration
	{
		bool world = false;      // the iteration shows the world (FrameKind::World): S5 counts only those
		float gameDelta = 0.0f;  // the game time it stepped (0 while paused): CS's own engine writes
	};

	/**
	* @brief Game thread, once per main iteration, whether or not it publishes a snapshot (render-effects.md 5.1): the main thread's
	* render-unsafe bit read for the group's end (S4), the decal tests (S17), the fade enable count (S5) and CS's own engine writes.
	* Native only.
	*/
	void EveryIteration(const Iteration& a_iteration);

	/**
	* @brief Game thread, once per capture, after EveryIteration: what needs the capture's main camera, the actor pre-cull (S6) and the
	* animated roots' verdicts (S7, written at the group's end). Native only.
	*/
	void EveryCapture(const FrameSnapshot& a_snapshot);

	/**
	* @brief Game thread, right after the snapshot is built and before the render half: EveryIteration, then EveryCapture. Today every
	* main iteration captures. Native only.
	*/
	void AfterCapture(const FrameSnapshot& a_snapshot);

	/**
	* @brief Main thread, at the update's frame-job wait, first of its callbacks: the post-render list's Sky, Shared particles and
	* Update grass jobs that job threads reached in the update, run here instead (render-effects.md 5.4). Native only.
	*/
	void AtFrameJobsJoined();

	/** @brief Game thread, at the update's copy group's seal, after the render half ran a_renders times (0 for a skipped update). Native only. */
	void AtSeal(std::uint32_t a_renders);

	/**
	* @brief The main thread at the update's copy group's seal (or, where the group gates, the thread that ends it): S7 and S8, the
	* main thread's render-unsafe bit, the frame counter, then stage events 5-9 of the main thread's set, in that order. Native only. It runs once per update, after AtSeal's update's
	* capture, and the main thread does not pass the update's frame-job wait before it.
	*/
	void AfterGroup();

	/** @brief Marks the render half on the game thread, so the engine's own stage signals inside it are skipped. */
	class RenderHalfScope
	{
	public:
		RenderHalfScope();
		~RenderHalfScope();
		RenderHalfScope(const RenderHalfScope&) = delete;
		RenderHalfScope& operator=(const RenderHalfScope&) = delete;
	};

	/** @brief The counters since the last call, as one log line, or empty outside native. */
	std::string TakeStatsLine();
}
