#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <cstdint>
#include <string>

/**
* @brief The engine render half's side effects that game code reads, produced by CS on the game thread in the graph modes.
*
* Plain D3D11 keeps the engine's writes. In the graph modes the engine's own writes are turned off where that is
* safe, so each value has one producer, and the cadence test mode's skipped updates get the same values as rendered ones.
*
* - Render stages 5 to 9 of the main thread's set are signalled by CS, not where the engine's draws were (ReleaseWriters): in native all at
*   the update's copy group's seal, the capture's end (Snapshot/CopyGroup.h); in guest 5 at the game half's end, 6 and 7 after the depth
*   pass, and 8 and 9 at the seal, which is at the present.
* - gFrameCounter (State+0x4C, AE 1.7.104 +0x54) moves once per game update, before stage 5, not in Renderer::End.
* - The main thread's render-unsafe bit is cleared before stage 6, not after the world draw.
* - The fade enable globals come back on 20 world updates after a teleport, counted here, not in Main::Draw.
* - The actor pre-cull (kNotVisible, Actor+0x27C) is decided by a CPU frustum test here; the engine's culler is skipped.
* - kAccumulated for the animated references' roots DCLF has no verdict for, from a CPU frustum test, written before stage 5
*   so the next update's animation jobs read it, after the group's fade seeds.
* - Both of those test the capture's main camera and every main camera the render side drew since the last capture (PostDrawnView).
*   The engine's culler decides the next update's animation from the camera it drew, so this keeps its one-update lag.
* - The fade step the main camera's cull gave those roots in view (BSFadeNode::OnVisible's fade part), once per update.
* - The main camera's list culls (DrawWorld_BuildSceneLists, the list accumulation jobs, FirstPersonCulling, the list clears)
*   are not run: the effects above and DCLF produce what game code read of them.
* - The stealth light level's light membership (Snapshot/StealthLights.h).
* - Queued decal occlusion tests are answered "visible" here; the pending array is cleared before the render half.
* - The post-render list's Sky, Shared particles and Update grass jobs run on the main thread after the frame-job wait, once per
*   main iteration (AtFrameJobsJoined); on job threads they only count.
* - The current camera (414580), which the depth-of-field modifier instances read, is the world camera from stage 5 on.
* - CS's own per-update engine writes, after the capture (plain D3D11 makes them at each frame's end, State::Reset): the LOD blend ring
*   (LODBlendRingFix), the sun's light mask bits (SunShadowMaskFix), the character light (Subsurface Scattering's settings),
*   ApplyReflections kept off and bEnableImprovedSnow kept false.
*/
namespace Snapshot::SideEffects
{
	/** @brief Native only: turns off the engine's writes listed above. Called by Snapshot::InstallHooks. */
	void InstallHooks();

	/** @brief Whether the hooks are installed: native mode. Any thread, after Hooks::Install. */
	bool Installed();

	/**
	* @brief Game thread, right after the snapshot is built and before the render half: the main iteration's side effects (the main
	* thread's render-unsafe bit for the seal, the decal tests, the fade enable count and CS's own engine writes), then what
	* needs the capture's main camera (the actor pre-cull and the animated roots' verdicts). Every main iteration captures. Native only.
	*/
	void AfterCapture(const FrameSnapshot& a_snapshot);

	/**
	* @brief Render thread, once a render frame: the main camera the frame draws (FrameCamera::View()) and the snapshot it draws. The
	* next capture counts what this view shows as in view for the actor pre-cull and the animated roots' verdicts. Native only, a no-op
	* otherwise.
	*/
	void PostDrawnView(const FrameSnapshot& a_snapshot, const CameraView& a_view);

	/**
	* @brief Main thread, at the update's frame-job wait, first of its callbacks: the post-render list's Sky, Shared particles and
	* Update grass jobs that job threads reached in the update, run here instead. Native only.
	*/
	void AtFrameJobsJoined();

	/** @brief Game thread, at the update's copy group's seal, after the render half ran a_renders times (0 for a skipped update). Native only. */
	void AtSeal(std::uint32_t a_renders);

	/**
	* @brief Main thread, after the update's capture: the engine's jobs that wait for stages up to a_last (5 to 9) may run. Before stage 5 it
	* writes what they read (kAccumulated and the fade step, the current camera, the frame counter); before stage 6 it clears the main
	* thread's render-unsafe bit. A stage already signalled in the update is not signalled again. Graph modes only.
	*/
	void ReleaseWriters(std::uint32_t a_last);

	/**
	* @brief The main thread at the update's copy group's seal: releases what ReleaseWriters has not released yet, once per update. The main
	* thread does not pass the update's frame-job wait before it. Graph modes only.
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
