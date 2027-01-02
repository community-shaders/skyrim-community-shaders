#pragma once

// The Intel GPU capture: the driver's hardware counters for every pass of a frame (RemoteControl's GpuCounters), under intel/. The
// counters need a driver extension that is enabled with the graphics device, so the setting (CommunityShaders/IntelGpuCapture.json)
// applies at the next launch. Measuring records the graph again, so it starts when the capture's window ends.

namespace Diagnostics::Sections::Intel
{
	/** @brief SKSEPlugin_Load, after the graphics API is chosen and before the device is made: reads the setting and sets switches. */
	void Launch();

	/** @brief Install only. */
	void Register();

	/** @brief Render thread. */
	void DrawControls();
	/** @brief On this session. */
	bool Active();
}
