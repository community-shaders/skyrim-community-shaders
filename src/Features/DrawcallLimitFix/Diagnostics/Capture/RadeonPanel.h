#pragma once

// The AMD GPU capture: AMD's Radeon Developer Panel command line tool (RadeonDeveloperPanelCLI.exe, shipped in
// CommunityShaders/bin/RadeonDeveloperPanel) run beside the game as a child process. The driver connects to it when the game
// creates its graphics device, so it starts at plugin load. Its mode comes from the "AMD GPU capture" setting, kept in
// CommunityShaders/AmdGpuCapture.json and read at plugin load, so a change applies at the next launch:
// - Profile: an RGP profile, taken once in the middle of a diagnostic capture's window. Profilers see pass names: DXVK forwards
//   D3D11 annotations as debug labels (DXVK_DEBUG=capture unless DXVK_DEBUG is set), and native Vulkan turns on debug labels
//   without the validation layer (CS_ORG_NATIVE_DEBUG_LABELS).
// - Memory trace: the RMV trace of the whole session, with snapshot markers at the window's start and end, written at the end.
// - Crash dump: an RGD dump and its text and JSON summaries when the GPU crashes or hangs. The tool outlives the game here, so it
//   can finish the dump; the next launch stops it.
// The tool's files go to <SKSE log folder>/AmdGpuCapture/<date>-<time>/ (its output in cli.log), and the capture adds them to its
// zip under amd/.

#include <cstdint>
#include <memory>

namespace DCLF::Capture
{
	struct Session;
}

namespace DCLF::Capture::Radeon
{
	enum class Mode : std::uint8_t
	{
		Off,
		Profile,  // RGP
		Memory,   // RMV
		Crash,    // RGD
		ProfileTraced,  // RGP with instruction tracing
		Count
	};

	/** @brief Whether a_mode takes an RGP profile. */
	constexpr bool IsProfile(Mode a_mode) { return a_mode == Mode::Profile || a_mode == Mode::ProfileTraced; }

	/**
	 * @brief SKSEPlugin_Load, after the graphics API is chosen and before DXVK loads: reads the setting and, unless it is Off, starts
	 * the tool when this machine has an AMD display adapter (or none can be named) and waits for it to listen. Main thread.
	 */
	void Launch();

	/** @brief The mode this session launched with. Any thread. */
	Mode SessionMode();

	/** @brief The capture's window started: the memory trace's start marker, and the profile's timer. Render thread. */
	void OnWindowStart(const std::shared_ptr<Session>& a_session);

	/** @brief The capture's window ended: the memory trace's end marker and its dump. Render thread. */
	void OnWindowEnd(Session& a_session);

	/** @brief Waits for the tool's file of this capture and adds it, the crash dumps and the tool's output under amd/. Worker thread. */
	void Package(Session& a_session);

	/** @brief The setting and the tool's status line, in the capture's controls. Render thread. */
	void DrawControls();
}
