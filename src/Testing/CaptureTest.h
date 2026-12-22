#pragma once

#include <string>

/**
 * @brief The test side of the diagnostic capture (src/Diagnostics/Capture/): captures started and cancelled by steps, and sections that fail.
 *
 * Steps run on the game thread in the native modes, and a capture belongs to the render thread. So a step only sends an order, and the
 * render thread takes it after its Present. Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::CaptureTest
{
	/** @brief Install only: registers the sections CS_TEST_CAPTURE_SECTIONS names. */
	void Install();

	/** @brief Render side, after every Present and the capture's step in it (Testing::OnFrameEnd): the steps' orders. */
	void OnFrameEnd();

	/** @brief The step thread: starts a capture of a_seconds at the next Present. */
	void Request(float a_seconds);

	/** @brief The step thread: packages what the last session left (Diagnostics/Sections/Recovery.h). An error in the log when there is nothing. */
	void RequestLastSession();

	/**
	 * @brief The step thread: starts a capture and cancels it. a_order is "<phase>[:<presents>]", the phase to cancel in (armed, priming,
	 * recording, finishing, packaging) and how many Presents after it began, or "section=<name>[:<presents>]", the section that must have
	 * something on. False with a_error for another text.
	 */
	bool RequestCancelled(const std::string& a_order, std::string& a_error);

	/** @brief The step thread: whether the capture of the last Request ended. */
	bool Done();

	/** @brief The step thread: whether the last cancelled capture's folder is gone, which nothing it started holds then, and it was checked after that. */
	bool CancelSettled();

	/** @brief The step thread, once CancelSettled holds: false with a_error when the phase never came or something stayed armed. */
	bool CancelCheck(std::string& a_error);
}
