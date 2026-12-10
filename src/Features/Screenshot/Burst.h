#pragma once

#include "Features/Screenshot/ORGScreenshot.h"

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace DirectX
{
	struct Image;
	class ScratchImage;
}

/**
* @brief A screenshot burst: captures of consecutive rendered frames for the test harness's flicker check (cs-test's `burst`
* step). Each frame is reduced to a grid of cell lumas on the screenshot worker; PNGs are optional. The files go into one folder:
* burst.json (the frames: Present, render frame, snapshot, repeat; the skipped frames; the frame times) and grid.bin.
*
* A watch (cs-test's `flicker-watch` step) is a burst with no end, for interactive runs: it reads back every rendered frame until
* the game exits and scores each one on the worker as it arrives, against the frames just before it. A cell spikes when it was
* steady, moves away for one or two frames and comes back: flicker.py's spike, less how much the cell moved in the frame before and
* the frame after the hold, so continuous motion (foliage in the wind, a turning camera) scores nothing. A tile's spike is the larger
* of its cells' mean spike and the same spike of the tile's mean luma: under motion every cell changes each frame and its own spike
* is subtracted away, while a region that darkens or brightens as a whole still moves the tile's mean, which motion leaves smooth.
* A frame whose worst tile spikes over the threshold is an event: a log line, a line in events.jsonl and PNGs of the frames around
* it in e<number>/. Unless the watch records (Watch::record), nothing else is kept, so a watch runs for as long as the game does.
* A recording watch also appends every scored frame's grid to record/grid.bin and its labels and drawn camera to
* record/frames.jsonl, so a run can be scored again offline with another measure.
*/
namespace ScreenshotBurst
{
	// The grid of cell lumas each frame becomes: 8x8 pixel cells at 1920x1080.
	constexpr std::uint32_t kCellsX = 240;
	constexpr std::uint32_t kCellsY = 135;
	// Readback buffers a burst asks the render graph for: a readback takes about eight capture points.
	constexpr std::size_t kRing = 12;

	/** @brief One captured frame. */
	struct Frame
	{
		std::uint32_t index = 0;  // the capture's place in the burst
		ORGScreenshot::Frame frame;
		double timeMs = 0.0;              // the capture's Present, from the burst's first
		std::vector<std::uint16_t> grid;  // kCellsY rows of kCellsX cell lumas, times 256; empty when the frame was lost
		std::uint32_t sourceChanges = 0;  // a watch: the source changes before this capture (the window starts again at a change)
		std::array<float, 12> camera{};   // a watch: the drawn camera's eye (x, y, z) and view rows, at the capture
	};

	// A watch's tiles: 5x5 cells, 40x40 pixels at 1080p (flicker.py's TILE_X, TILE_Y).
	constexpr std::uint32_t kTileCells = 5;
	constexpr std::uint32_t kTilesX = (kCellsX + kTileCells - 1) / kTileCells;
	constexpr std::uint32_t kTilesY = (kCellsY + kTileCells - 1) / kTileCells;
	// The frames a watch keeps: a two-frame hold with two frames before and two after it.
	constexpr std::size_t kWatchWindow = 6;

	/** @brief A watch's frame in its window: the frame and the image a PNG is saved from when an event names it. */
	struct WatchFrame
	{
		Frame frame;
		std::shared_ptr<DirectX::ScratchImage> image;  // the cropped frame, kept for an event's PNG
	};

	/** @brief A watch's event: a frame whose worst tile spiked over the threshold. */
	struct WatchEvent
	{
		std::uint64_t number = 0;
		float spike = 0.0f;
		std::uint32_t hold = 1;           // frames the change held before it came back
		std::uint32_t tile = 0;           // the worst tile, row-major in kTilesX
		std::uint32_t tilesOver = 0;      // tiles over the threshold
		std::uint32_t tilesHalf = 0;      // tiles over half the threshold
		std::vector<std::size_t> window;  // the window's frames involved, oldest first (indices into the window)
		bool consecutive = true;          // the involved frames are consecutive Presents
		float cameraMotion = 0.0f;        // the camera's largest move between two of the involved frames (CameraDistance)
		bool save = true;                 // its PNGs are written (not when the watch already saved its limit or one just now)
	};

	/** @brief A watch's state, on the worker. */
	struct Watch
	{
		float threshold = 20.0f;
		bool record = false;  // every frame's grid and labels go to record/ (about 64 KB a frame)
		std::unique_ptr<std::ofstream> recordGrid, recordFrames;
		std::uint64_t recorded = 0;
		std::uint32_t maxSaved = 300;    // events with PNGs; later events are logged and listed only
		std::uint32_t quietFrames = 30;  // frames after a saved event before the next one is saved
		std::deque<WatchFrame> window;
		std::optional<std::array<float, kTilesX * kTilesY>> lastOne;  // the previous frame's one-frame spikes, per tile
		std::uint64_t scored = 0;
		std::uint64_t events = 0;
		std::uint64_t cameraEvents = 0;  // spikes over the threshold while the camera moved away and back, not counted as events
		std::uint64_t movingEvents = 0;  // spikes over the threshold while the camera moved fast, not counted as events
		std::uint64_t saved = 0;
		std::uint64_t lastSavedIndex = 0;
		float worst = 0.0f;
		std::uint64_t worstEvent = 0;
		std::uint32_t sourceChanges = 0;
	};

	/** @brief A frame the burst did not capture, and why. */
	struct Skip
	{
		std::uint32_t present = 0;
		std::string why;
	};

	/** @brief Shared by the render thread, which asks the captures, and the worker, which reduces them and writes the files. */
	struct Burst
	{
		std::filesystem::path directory;
		std::uint32_t count = 0;
		bool png = true;
		std::uint64_t minSnapshot = 0;
		bool watch = false;              // no count: captures until the game exits, scored as they arrive (Watch)
		std::int32_t engineTarget = -1;  // an engine render target to capture instead of the frame (RE::RENDER_TARGETS), -1 for the frame

		// Render thread.
		bool started = false;
		std::uint32_t asked = 0;     // captures asked, each one a frame
		std::uint32_t attempts = 0;  // frames since the first capture
		std::uint32_t handed = 0;    // captures handed to the worker
		std::uint32_t lastPresent = ~0u;
		std::uint32_t waited = 0;  // frames waited for the render graph's ring before the first capture
		std::uint32_t idle = 0;    // frames since the last capture was asked, once every one is
		double startMs = 0.0;
		double preFrameMs = 0.0;  // the median frame time of the frames before the burst
		std::string source;
		std::uint32_t sourceChanges = 0;  // a watch follows the source; a burst skips frames from another
		std::vector<Skip> skipped;
		std::uint64_t skippedTotal = 0;  // a watch lists only its first skips

		// Worker.
		std::mutex mutex;
		std::vector<Frame> frames;
		std::uint32_t width = 0, height = 0;
		Watch watchState;
	};

	/** @brief The cell lumas (Rec. 601, 8-bit, times 256) of an 8-bit BGRX or RGBA image. Empty for other formats. */
	std::vector<std::uint16_t> Grid(const DirectX::Image& a_image);

	/** @brief Writes burst.json and grid.bin. Worker. */
	void Write(Burst& a_burst);

	/**
	* @brief A watch's next frame, with a grid, on the worker: it joins the window and is scored. Returns the event it makes, if any.
	* The caller saves the event's PNGs from the window (a_burst.watchState.window) and then calls RecordEvent.
	*/
	std::optional<WatchEvent> Observe(Burst& a_burst, WatchFrame&& a_frame);

	/** @brief Where the PNG of an event's a_involved-th frame (in WatchEvent::window's order) goes. */
	std::filesystem::path EventPng(const Burst& a_burst, const WatchEvent& a_event, std::size_t a_involved);

	/** @brief Logs the event and appends it to events.jsonl, naming its PNGs when they were saved. Worker. */
	void RecordEvent(Burst& a_burst, const WatchEvent& a_event);

	/** @brief Milliseconds on a steady clock. */
	double NowMs();
}
