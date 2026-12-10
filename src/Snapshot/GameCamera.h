#pragma once

#include "Snapshot/FrameSnapshot.h"

/**
* @brief The game's camera as a snapshot holds it: the camera the game updated with, not the one a render frame draws.
*
* Render frames draw from FrameCamera::View(): this camera placed by the presentation blend and turned by late look (Camera
* Latency Fix), which in third person moves the eye by up to the orbit's radius. Shaders put the drawn eye at the origin of
* camera-relative space. Render-side code therefore places, culls and makes things camera-relative with the drawn camera
* (FrameCamera::View(), FrameCamera::DrawnEye()), and capture code reads this camera through Builder::GameCamera() and keeps
* its outputs absolute.
*
* This header is for the presentation itself (Publication, FrameCamera, PresentationClock, SideEffects, late look) and for the
* few readers that need the game's camera as such, each with a comment saying why.
*/
namespace Snapshot
{
	struct GameCameraAccess
	{
		/** @brief The game's main camera at the snapshot's capture. */
		static const CameraView& Main(const FrameSnapshot& a_snapshot) { return a_snapshot.cameras.Current(ViewId::Main); }

		/** @brief The main camera's sample at the capture, for the presentation blend. */
		static const CameraSample& Sample(const FrameSnapshot& a_snapshot) { return a_snapshot.camera; }

		/** @brief The previous published game update's sample: the presentation blend's pair (invalid for the first). */
		static const CameraSample& PreviousSample(const FrameSnapshot& a_snapshot) { return a_snapshot.previousCamera; }

		/** @brief The capture's writes (Publication). Game thread, before the snapshot is published. */
		static CameraView& MainForCapture(FrameSnapshot& a_snapshot) { return a_snapshot.cameras.current[static_cast<std::size_t>(ViewId::Main)]; }
		static CameraSample& SampleForCapture(FrameSnapshot& a_snapshot) { return a_snapshot.camera; }
		static CameraSample& PreviousSampleForCapture(FrameSnapshot& a_snapshot) { return a_snapshot.previousCamera; }
	};
}
