#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * @brief The engine render half's writes that game code reads. CS makes them on the game thread, whether or not the update is rendered, and the engine's
 * own are turned off.
 *
 * - At the capture (AfterCapture): the actor pre-cull and kAccumulated of the animated roots DCLF has no verdict for, against every main camera drawn since
 * the last capture; the fade enable globals; the decals' occlusion tests; the character light, ApplyReflections and bEnableImprovedSnow.
 * - At the end of the update's game half, before stages 5 to 9 are signalled (ReleaseWriters): one fade step of those roots, gFrameCounter, the current camera (414580),
 * the point the master particle systems emit nearest to (SE 524699, AE 411319) and the main thread's render-unsafe bit.
 * - After the frame-job wait (AtFrameJobsJoined): the post-render list's Sky, Shared particles and Update grass jobs.
 */
namespace Snapshot::SideEffects
{
	void InstallHooks();

	/** @brief Game thread, right after the snapshot is built. */
	void AfterCapture(const FrameSnapshot& a_snapshot);

	/** @brief Render thread. The next capture counts the camera as a view. */
	void PostDrawnView(const FrameSnapshot& a_snapshot, const CameraView& a_view);

	/** @brief Main thread, first of the frame-job wait's callbacks. */
	void AtFrameJobsJoined();

	/** @brief Main thread, once per update. Stages 5 to 9 start. */
	void ReleaseWriters();

	/** @brief The engine's own stage signals inside the render half are skipped. */
	class RenderHalfScope
	{
	public:
		RenderHalfScope();
		~RenderHalfScope();
		RenderHalfScope(const RenderHalfScope&) = delete;
		RenderHalfScope& operator=(const RenderHalfScope&) = delete;
	};

	/** @brief One log line of the counters since the last call. */
	std::string TakeStatsLine();
}
