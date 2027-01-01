#pragma once

#include "Snapshot/FrameSnapshot.h"

/**
 * @brief The camera the game updated with, for the presentation itself and the few readers that need it as such, each with a comment saying why.
 * Render-side code uses FrameCamera::View() and DrawnEye(), capture code Builder::GameCamera().
 */
namespace Snapshot
{
	struct GameCameraAccess
	{
		static const CameraView& Main(const FrameSnapshot& a_snapshot) { return a_snapshot.camera.view; }

		static const CameraSample& Sample(const FrameSnapshot& a_snapshot) { return a_snapshot.camera; }

		/** @brief Invalid for the first game update. */
		static const CameraSample& PreviousSample(const FrameSnapshot& a_snapshot) { return a_snapshot.previousCamera; }

		static CameraSample& SampleForCapture(FrameSnapshot& a_snapshot) { return a_snapshot.camera; }
		static CameraSample& PreviousSampleForCapture(FrameSnapshot& a_snapshot) { return a_snapshot.previousCamera; }

		/**
		 * @brief The point third person's camera turns around: a vertical axis through the player, at the camera anchor's height. In free rotation the
		 * anchor itself stands about 50 units off, over the shoulder. For another target the anchor stays the pivot.
		 */
		static RE::NiPoint3 OrbitPivot(const RE::NiAVObject& a_anchor, const RE::Actor* a_target)
		{
			RE::NiPoint3 pivot = a_anchor.world.translate;
			if (a_target && a_target->IsPlayerRef()) {
				pivot.x = a_target->data.location.x;
				pivot.y = a_target->data.location.y;
			}
			return pivot;
		}
	};
}
