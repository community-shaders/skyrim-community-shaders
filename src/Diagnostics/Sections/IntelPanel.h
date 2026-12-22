#pragma once

// The Intel GPU capture: the driver's hardware counters for every pass of a frame (RemoteControl's GpuCounters), added to a
// diagnostic capture under intel/. The counters need a driver extension that is enabled when the graphics device is created, so the
// setting, kept in CommunityShaders/IntelGpuCapture.json, applies at the next launch. While it is on, the log also has each
// pipeline's SIMD width and scratch memory.
//
// Measuring records the graph again, so it starts when the capture's window ends, and the packaging waits for it.

namespace Diagnostics::Sections::Intel
{
	/** @brief SKSEPlugin_Load, after the graphics API is chosen: reads the setting and sets the switches the device is created with. */
	void Launch();

	/** @brief Install only: the capture's intel/ folder. */
	void Register();

	/** @brief The setting and its status line, in the capture's controls. Render thread. */
	void DrawControls();
	/** @brief Whether the Intel GPU capture is on this session. */
	bool Active();
	/** @brief Render thread, in a capture: whether this capture's counters are still being measured. */
	bool Measuring();
}
