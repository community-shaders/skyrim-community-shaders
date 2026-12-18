#pragma once

// The diagnostic capture. A player presses one menu button while a problem is visible. It records DCLF's state at the start
// and end of a short window and its behaviour in between, and writes one zip to send back.
// The zip holds every log line of the window, including a report window flushed to cover exactly the capture, the fade and
// growth censuses, a per-frame sample ring (frames.csv: the driver's VRAM usage, the kernel's video and shared GPU memory, the
// process's commit and working set, the render thread's wait, the threads' CPU times, the GPU's clocks, power and temperature,
// and each frame's GPU time per epoch and per main opaque pass), the environment (with the
// adapter, driver, backend and DCLF's draw path), settings, load order, DLLs, logs and a screenshot. The render graph times every
// pass from the request on, and the window starts once a timed epoch completed: gpu-passes.csv has every timed range,
// gpu-summary.txt the window's per-frame means. Without a render graph (System Direct3D 11) the same files hold D3D11 timestamps:
// the whole frame, the engine's phases and CS's passes (GpuFrameTimer.h). pass-stats.csv has the main passes' pipeline statistics. start/ and end/ each
// hold a vram.json (Vram::WriteJson): every resource by owner, reconciled against the driver's device-local and other heaps,
// with each engine texture's age and holder counts and the replaced graph versions still held; a memory.json (the process's,
// the machine's and the GPU's memory from the kernel and every allocator); and an address-space.csv (the committed address
// space by type, module and allocation). end/ also holds BasicRHI's driver objects and memory report (driver-memory.json) and
// its live memory CSVs (live-memory.csv). In native it also
// holds a shadows folder: the sun trace's rows (the cascades' fit and their maps' draws against what the mask reads), three
// shots of the shadow mask that show both sun cascades' maps and name a caster flattened across one, the object slot table and
// the frame's rows and palettes checked against the engine (Features/ShadowMask/SunWatch.cpp; tools/dclf-capture-shadows.py).
// mesh/ holds an object picture of one frame (which draw and triangle made each pixel), the checks of every mesh it draws against
// what the engine gave, and those meshes' histories (Diagnostics/MeshCapture/MeshCapture.h, tools/read-mesh-capture.py).
// In a cell with a portal graph with rooms, portals.txt holds one portal dump of the main camera's walk with every root's line,
// and the room placements of the player's cell (Features/Portals/Diagnostics/PortalCapture.h). portals/ holds the window's portal
// history, a row per frame: the walks, the drawn views against them, the roots each frame's programs culled in the drawn view, the
// graph and its timeline, and every shadow light candidate with its rooms (Features/Portals/Diagnostics/PortalHistory.h).
// screen/ answers which screen buffer has the wrong size and which pass made it: the sizes every pass was given, pictures of the
// screen-sized buffers and the session's size changes, the findings in screen/summary.txt (Diagnostics/Screen/ScreenCapture.h).
// It and the screenshot are taken before the timings start, whose switch records every pass again.
// In native it also holds a ui folder: the UI trace of the window's first presents, every menu and HUD draw with the textures
// it read and what they resolved to, the CS UI texture census and dumps of those textures (EnginePorts/Scaleform/UiTrace.h;
// ui/README.txt says how to read it).
// The render thread drives it from Present. The scene lane writes its sections at a pass's end. A worker writes and zips the rest.

#include <cstdint>
#include <filesystem>
#include <string>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Capture
{
	enum class Phase : std::uint8_t
	{
		Idle,       // nothing running
		Armed,      // waiting for the menu to close
		Priming,    // taking the screen buffers, then waiting for the GPU's first frame timed per pass, which starts the window
		Recording,  // the window
		Finishing,  // waiting for the reports and the scene lane's sections
		Packaging,  // the worker writes the bundle and zips it
	};

	/** @brief What the menu shows. */
	struct Status
	{
		Phase phase = Phase::Idle;
		float progress = 0.0f;             // the window's elapsed fraction while recording
		std::filesystem::path lastResult;  // the last zip, or the folder when zipping failed
		std::string lastError;             // why the last capture failed, or what it could not include
	};

	/**
	 * @brief Starts a capture of a_seconds. From the menu it starts two seconds after the menu closes, so the menu is in neither
	 * the screenshot nor the timings. With the render graph the window then waits for the screen buffers and the GPU's first frame timed per pass
	 * (Phase::Priming). Does nothing while a capture runs. Render thread.
	 */
	void Request(float a_seconds, bool a_immediate);

	/**
	 * @brief The capture hotkey: starts a capture at once, of the length set in the menu and with the menu open or not. A capture
	 * still waiting for the menu to close starts too. Does nothing while one runs. Render thread.
	 */
	void RequestNow();

	/** @brief Stops an armed or recording capture and deletes its folder. Render thread. */
	void Cancel();

	/** @brief The capture's state, for the menu. Any thread. */
	Status GetStatus();

	/** @brief True while a capture records its window. Any thread. */
	bool Recording();

	/** @brief Advances the capture. Render thread, every Present, installed or not. */
	void OnPresent();

	/** @brief Writes the scene sections a capture asked for. Scene lane, at a pass's end. */
	void RunSceneLaneWork();

	/** @brief The capture's menu controls. Render thread. */
	void DrawControls();
}
