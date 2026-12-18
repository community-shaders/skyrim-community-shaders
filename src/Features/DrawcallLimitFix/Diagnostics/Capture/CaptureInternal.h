#pragma once

// The capture's state shared between the render thread, the scene lane and the packaging worker.

#include "Capture.h"

#include "SceneRenderer/Render/Main/PassStatsCapture.h"
#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenCapture.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "GpuFrameTimer.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <BasicTelemetry/ProcessMemory.h>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace spdlog::sinks
{
	class sink;
}

namespace DCLF::Capture
{
	/** @brief One Present while recording (frames.csv). */
	struct FrameSample
	{
		std::uint32_t frame = 0;
		float presentMs = 0.0f;                 // Present to Present
		std::uint32_t dclfUs = 0;               // DCLF's render-thread time in the last finished frame
		std::uint32_t sceneLag = 0;             // frames since the last scene pass ended
		std::uint32_t notReady = 0;             // epochs skipped so far in the report window
		std::array<std::uint32_t, 4> queued{};  // the scene executor's queued jobs, by domain
		std::uint64_t renderFrame = 0;          // State::frameCount at this Present: the GPU epochs submitted under it are this frame's
		std::uint32_t vramMB = 0;               // device-local usage as the driver reports it, read every 10th Present
		std::uint32_t budgetMB = 0;             // the kernel's video memory budget for this process, read with vramMB
		std::uint32_t nonLocalMB = 0;           // the kernel's count of system memory the GPU maps for this process, read with vramMB
		std::uint32_t privateMB = 0;            // the process's commit charge, read with vramMB
		std::uint32_t workingSetMB = 0;         // the process's pages in RAM, read with vramMB
		float renderWaitMs = 0.0f;              // of presentMs, the render thread's wait for the GPU or the display
		std::array<float, 3> threadCpuMs{};     // CPU time of the main, render and submission threads since the last Present
		basic_telemetry::process_memory::GpuClocks clocks;  // read off the render thread after every 10th Present
		bool loading = false;
		bool running = false;  // DCLF ran this frame
		bool cpuPipeline = false;
		bool interior = false;
	};

	/** @brief What the main thread reads for the bundle. */
	struct MainThreadInfo
	{
		std::string loadOrder;
		std::string location;    // JSON text
		std::uint32_t cell = 0;  // the player's cell's form ID, zero without one
	};

	/** @brief One capture, from its start to its zip. */
	struct Session
	{
		std::uint32_t id = 0;
		std::filesystem::path dir;
		float seconds = 10.0f;
		bool fromMenu = true;
		bool shadows = false;  // the sun trace runs for this capture (native only)
		bool ui = false;       // the UI trace runs for this capture (native only), until ui/ is written

		std::chrono::system_clock::time_point startWall;
		std::chrono::steady_clock::time_point start, end;
		std::uint32_t startFrame = 0, endFrame = 0;
		std::uint64_t startRenderFrame = 0, endRenderFrame = 0;  // State::frameCount at the window's first and last Present

		// GPU timing: the render graph times every epoch's passes from the request on (RenderGraphRuntime::BeginCaptureTiming).
		// The window starts once an epoch timed that way has completed (or at primingDeadline, noted as a failure).
		bool gpuTiming = false;
		std::chrono::steady_clock::time_point primingDeadline;
		std::vector<RenderGraphRuntime::CapturedEpoch> epochs;  // completed during the window and the finish, nothing past capacity
		std::uint64_t epochsDropped = 0;
		std::uint64_t lastEpochRenderFrame = 0;  // the latest completed epoch's render frame: the finish waits for the window's last

		// GPU timing without a render graph: GpuFrameTimer's D3D11 queries, from the request on. The window starts once the GPU
		// finished a timed frame.
		bool d3d11Timing = false;
		std::vector<GpuFrameTimer::Frame> d3d11Frames;
		std::uint64_t d3d11Missed = 0;  // frames not timed, the priming ones too
		std::uint64_t lastD3D11Frame = 0;

		// The last values the render thread's wait and the threads' CPU times were read at. They only grow.
		double lastWaitMs = 0.0;
		std::array<double, 3> lastThreadCpuMs{};

		// The GPU's clocks are read by a worker, one read at a time.
		std::mutex clocksMutex;
		basic_telemetry::process_memory::GpuClocks clocks;
		std::atomic<bool> clocksReading{ false };

		// The main passes' pipeline statistics, sampled with vramMB while the window records.
		bool passStats = false;
		PassStatsCapture::Sample passStatsSum;
		std::uint32_t passStatsSamples = 0;

		// The adapter the kernel's figures are read for (the game's D3D11 device's), zero for the one used most.
		std::uint32_t luidLow = 0;
		std::int32_t luidHigh = 0;
		std::uint32_t budgetMB = 0, nonLocalMB = 0, privateMB = 0, workingSetMB = 0;  // the last kernel and process read

		// Jobs the capture posted to a worker (the address space walks, the streamed textures), each acknowledged once written.
		std::atomic<std::uint32_t> jobsAsked{ 0 }, jobsDone{ 0 };

		std::shared_ptr<spdlog::sinks::sink> tee;

		std::vector<FrameSample> frames;  // reserved at the start, nothing is added past capacity
		std::uint64_t framesDropped = 0;
		std::uint32_t vramMB = 0;  // the last device-local usage read

		// vram.json waits for the DXVK snapshot it asked for, so its D3D11 rows are the label's moment and not an older one.
		std::string vramLabel;  // empty when none is waiting
		std::uint64_t vramSerial = 0;
		std::chrono::steady_clock::time_point vramDeadline;

		// The scene lane's sections, asked for at the start and the end, each acknowledged once written.
		std::atomic<std::uint32_t> laneAsked{ 0 }, laneDone{ 0 };
		std::chrono::steady_clock::time_point finishDeadline;
		std::uint32_t finishFrames = 0;  // Presents since the end, so the render thread's flushed report has run

		// The render thread's parts as JSON text, written before packaging.
		std::string environment, features, settings;
		// portals.txt's portal dump, taken at the finish, or why there is none (Features/Portals/Diagnostics/PortalCapture.h).
		std::string portals, portalsAbsent;
		// The portals/ folder's rows, taken at the finish (Features/Portals/Diagnostics/PortalHistory.h). Null when none were recorded.
		std::shared_ptr<Features::Portals::History::Recording> portalHistory;
		// The cull/ folder's files (Diagnostics/Draws/CullHistory.h), taken at the finish. They reach back before the start.
		std::vector<std::pair<std::string, std::string>> cullHistory;
		// The screen/ folder's recording (Diagnostics/Screen/ScreenCapture.h), taken while Priming. Null when none was begun.
		bool screenPending = false;
		std::shared_ptr<Screen::Recording> screen;
		bool screenshotAsked = false;
		std::shared_future<MainThreadInfo> mainThread;

		// The manifest's note per section, "ok", "skipped: <why>" or "failed: <why>".
		std::mutex notesMutex;
		std::vector<std::pair<std::string, std::string>> sections;

		void Note(std::string a_section, std::string a_state)
		{
			std::lock_guard lock(notesMutex);
			sections.emplace_back(std::move(a_section), std::move(a_state));
		}
	};

	/** @brief The game's D3D11 device's adapter LUID. False without one. Render thread. */
	bool D3D11AdapterLuid(std::uint32_t& a_low, std::int32_t& a_high);

	/** @brief memory.json: the process's, the machine's and the GPU's memory now, from the kernel and every allocator that reports. Any thread. */
	std::string MemoryJson(std::uint32_t a_luidLow, std::int32_t a_luidHigh);

	/**
	 * @brief address-space.csv: the process's committed virtual memory by type and protection, images by module, and the largest
	 * private and mapped allocations. Any thread; a walk of every region, so a worker's.
	 */
	std::string AddressSpaceCsv();

	/** @brief texture-streaming.json: the budget, the target and what the streaming controller made of them at its last tick. Any thread. */
	std::string StreamingJson();

	/** @brief end/'s driver files: driver-memory.json and BasicRHI's live memory CSVs, each noted. Render thread. */
	void WriteDriverFiles(Session& a_session, const std::filesystem::path& a_dir);

	/** @brief environment.json's device part: the DXGI adapter, the graph device, the native backend and DCLF's draw path. Render thread. */
	json DeviceJson();

	/** @brief Writes the remaining files and zips the folder. Returns the zip's path, or the folder's when zipping failed. Worker thread. */
	std::filesystem::path Package(Session& a_session, std::string& a_error);

	/** @brief Replaces the user's profile path with %USERPROFILE%. Any thread. */
	std::string Redact(std::string a_text);
}
