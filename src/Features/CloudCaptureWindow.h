#pragma once

#include <cstdint>

/** @brief Tracks whether the cubemap faces captured so far all belong to the current sky. */
struct CloudCaptureWindow
{
	static constexpr uint32_t kNeverCaptured = UINT32_MAX;

	/** @brief Frames needed to redraw every face once. */
	uint32_t framesPerCube = 6;
	uint32_t lastCaptureFrame = kNeverCaptured;
	/** @brief First frame of the current unbroken run of captures. */
	uint32_t resumeFrame = kNeverCaptured;
	/** @brief resumeFrame of the run whose clouds were last copied for the readers. */
	uint32_t copiedRun = kNeverCaptured;

	/** @brief Records a face capture; the first one, or one after a gap of more than a cube, restarts the run. */
	void Record(uint32_t frame)
	{
		if (lastCaptureFrame == kNeverCaptured || frame - lastCaptureFrame > framesPerCube)
			resumeFrame = frame;
		lastCaptureFrame = frame;
	}

	/** @brief True while the last capture is at most one cube old and a full cube was redrawn since the run began. */
	bool IsCurrent(uint32_t frame) const
	{
		return lastCaptureFrame != kNeverCaptured && frame - lastCaptureFrame <= framesPerCube &&
		       frame - resumeFrame >= framesPerCube;
	}

	/** @brief Records that the readers' copy was taken from the current run. */
	void Copied() { copiedRun = resumeFrame; }

	/** @brief True while the captures are current and the readers' copy is of their run. */
	bool IsCopyCurrent(uint32_t frame) const { return IsCurrent(frame) && copiedRun == resumeFrame; }
};
