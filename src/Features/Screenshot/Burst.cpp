#include "Burst.h"

#include "Features/Upscaling/ORGUpscaling.h"

#include <DirectXTex.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <initializer_list>

namespace ScreenshotBurst
{
	std::vector<std::uint16_t> Grid(const DirectX::Image& a_image)
	{
		std::vector<std::uint16_t> grid;
		std::size_t r = 0, b = 2;
		switch (a_image.format) {
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			r = 2;
			b = 0;
			break;
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			break;
		default:
			return grid;
		}
		if (a_image.width < kCellsX || a_image.height < kCellsY || !a_image.pixels)
			return grid;
		grid.resize(std::size_t(kCellsX) * kCellsY);
		std::vector<std::uint64_t> sums(kCellsX);
		std::vector<std::size_t> xs(kCellsX + 1);
		for (std::uint32_t x = 0; x <= kCellsX; ++x)
			xs[x] = x * a_image.width / kCellsX;
		for (std::uint32_t cy = 0; cy < kCellsY; ++cy) {
			const std::size_t y0 = cy * a_image.height / kCellsY, y1 = (cy + 1) * a_image.height / kCellsY;
			std::ranges::fill(sums, 0);
			for (std::size_t y = y0; y < y1; ++y) {
				const auto* row = a_image.pixels + y * a_image.rowPitch;
				for (std::uint32_t cx = 0; cx < kCellsX; ++cx) {
					std::uint64_t sum = 0;
					for (std::size_t x = xs[cx]; x < xs[cx + 1]; ++x) {
						const auto* p = row + x * 4;
						// Rec. 601 weights in 1/1000.
						sum += 299u * p[r] + 587u * p[1] + 114u * p[b];
					}
					sums[cx] += sum;
				}
			}
			for (std::uint32_t cx = 0; cx < kCellsX; ++cx) {
				const auto pixels = (y1 - y0) * (xs[cx + 1] - xs[cx]);
				grid[std::size_t(cy) * kCellsX + cx] = static_cast<std::uint16_t>(std::min<std::uint64_t>(65535, sums[cx] * 256 / (1000 * pixels)));
			}
		}
		return grid;
	}

	void Write(Burst& a_burst)
	{
		std::scoped_lock lock(a_burst.mutex);
		auto& frames = a_burst.frames;
		std::ranges::sort(frames, {}, &Frame::index);
		std::error_code error;
		std::filesystem::create_directories(a_burst.directory, error);
		json out;
		out["version"] = 1;
		out["count"] = a_burst.count;
		out["width"] = a_burst.width;
		out["height"] = a_burst.height;
		out["cells"] = { kCellsX, kCellsY };
		out["source"] = a_burst.source;
		out["png"] = a_burst.png;
		out["pre_frame_ms"] = a_burst.preFrameMs;
		out["waited_frames"] = a_burst.waited;
		json list = json::array();
		std::ofstream grid(a_burst.directory / "grid.bin", std::ios::binary | std::ios::trunc);
		std::uint32_t written = 0;
		for (const auto& frame : frames) {
			const bool kept = frame.grid.size() == std::size_t(kCellsX) * kCellsY;
			list.push_back({ { "index", frame.index },
				{ "present", frame.frame.present },
				{ "render_frame", frame.frame.renderFrame },
				{ "snapshot", frame.frame.snapshot },
				{ "renders_of_snapshot", frame.frame.rendersOfSnapshot },
				{ "repeat", frame.frame.repeat },
				{ "t_ms", frame.timeMs },
				{ "grid", kept ? static_cast<int>(written) : -1 } });
			if (kept) {
				grid.write(reinterpret_cast<const char*>(frame.grid.data()), static_cast<std::streamsize>(frame.grid.size() * sizeof(std::uint16_t)));
				++written;
			}
		}
		out["frames"] = std::move(list);
		json skipped = json::array();
		for (const auto& skip : a_burst.skipped)
			skipped.push_back({ { "present", skip.present }, { "why", skip.why } });
		out["skipped"] = std::move(skipped);
		std::ofstream(a_burst.directory / "burst.json", std::ios::trunc) << out.dump(1);
		logger::info("[TEST] burst {}: {} of {} frames written ({} with a grid), {} skipped", a_burst.directory.filename().string(), frames.size(), a_burst.count,
			written, a_burst.skipped.size());
	}

	namespace
	{
		using Tiles = std::array<float, kTilesX * kTilesY>;

		// One cell's spike in steady surroundings: the held value's jump that came back, less the largest of how much it moved across
		// the hold (after against before) and in the frame before (before2 to before) and after it (after to after2).
		float SteadySpike(float a_before2, float a_before, float a_held, float a_after, float a_after2)
		{
			const float d1 = a_held - a_before, d2 = a_held - a_after;
			if (d1 * d2 <= 0.0f)
				return 0.0f;
			const float unsteady = std::max({ std::abs(a_after - a_before), std::abs(a_before - a_before2), std::abs(a_after2 - a_after) });
			return std::max(0.0f, std::min(std::abs(d1), std::abs(d2)) - unsteady);
		}

		// Per tile, the larger of two steady spikes for the hold made of a_held (one or two grids) between a_before and a_after, with
		// a_before2 and a_after2 the frames around them: the mean of its cells' spikes, and the spike of the tile's mean luma. Under a
		// turning camera or wind every cell changes each frame and its own spike is subtracted away; a region that darkens or brightens
		// as a whole still moves the tile's mean, which that motion leaves smooth.
		Tiles TileSpikes(const std::uint16_t* a_before2, const std::uint16_t* a_before, std::initializer_list<const std::uint16_t*> a_held,
			const std::uint16_t* a_after, const std::uint16_t* a_after2)
		{
			static_assert(kCellsX % kTileCells == 0 && kCellsY % kTileCells == 0, "every tile has kTileCells x kTileCells cells");
			Tiles tiles{};
			// The tiles' summed lumas in each frame: before2, before, held, after, after2.
			std::array<Tiles, 5> means{};
			constexpr float kLuma = 1.0f / 256.0f;
			const float heldScale = kLuma / static_cast<float>(a_held.size());
			for (std::uint32_t y = 0; y < kCellsY; ++y) {
				const std::size_t row = std::size_t(y) * kCellsX;
				const std::size_t tileRow = std::size_t(y / kTileCells) * kTilesX;
				for (std::uint32_t x = 0; x < kCellsX; ++x) {
					const std::size_t i = row + x;
					const std::size_t t = tileRow + x / kTileCells;
					std::uint32_t held = 0;
					for (const auto* grid : a_held)
						held += grid[i];
					const float values[5] = { a_before2[i] * kLuma, a_before[i] * kLuma, static_cast<float>(held) * heldScale, a_after[i] * kLuma,
						a_after2[i] * kLuma };
					tiles[t] += SteadySpike(values[0], values[1], values[2], values[3], values[4]);
					for (std::size_t f = 0; f < 5; ++f)
						means[f][t] += values[f];
				}
			}
			constexpr float kCells = static_cast<float>(kTileCells * kTileCells);
			for (std::size_t t = 0; t < tiles.size(); ++t) {
				const float mean = SteadySpike(means[0][t] / kCells, means[1][t] / kCells, means[2][t] / kCells, means[3][t] / kCells, means[4][t] / kCells);
				tiles[t] = std::max(tiles[t] / kCells, mean);
			}
			return tiles;
		}

		// How far apart two captures' cameras are: the largest change of a view row entry (about radians), or of the eye in units of
		// 100 game units, whichever is larger.
		float CameraDistance(const std::array<float, 12>& a_a, const std::array<float, 12>& a_b)
		{
			float distance = 0.0f;
			for (std::size_t i = 0; i < a_a.size(); ++i)
				distance = std::max(distance, std::abs(a_a[i] - a_b[i]) * (i < 3 ? 0.01f : 1.0f));
			return distance;
		}

		// Whether the camera moved away and came back over the held frames (between before and after): a camera shake or a look back. A
		// view row entry of 0.001 is about a pixel at 1080p; the eye's 0.01 is a game unit.
		bool CameraReturned(const std::deque<WatchFrame>& a_window, const std::vector<std::size_t>& a_involved)
		{
			constexpr float kMoved = 0.001f;
			const auto& before = a_window[a_involved[1]].frame.camera;
			const auto& after = a_window[a_involved[a_involved.size() - 2]].frame.camera;
			const float across = CameraDistance(before, after);
			for (std::size_t i = 2; i + 2 < a_involved.size(); ++i) {
				const auto& held = a_window[a_involved[i]].frame.camera;
				if (std::min(CameraDistance(before, held), CameraDistance(held, after)) - across > kMoved)
					return true;
			}
			return false;
		}

		// The involved frames are before2, before, the held one or two, after and after2.
		const char* Role(const WatchEvent& a_event, std::size_t a_involved)
		{
			const std::size_t count = a_event.window.size();
			if (a_involved == 0)
				return "before2";
			if (a_involved == 1)
				return "before";
			if (a_involved + 1 == count)
				return "after2";
			if (a_involved + 2 == count)
				return "after";
			return a_event.hold == 2 && a_involved == 3 ? "held2" : "held";
		}
	}

	namespace
	{
		// A recording watch's frame: its grid appended to record/grid.bin, its labels and drawn camera to record/frames.jsonl, where
		// "grid" is the frame's place in grid.bin. Flushed every frame: the game exits without closing them, so a buffered tail would
		// be lost (and frames.jsonl cut mid-line). A frame's line is written after its grid, so every line names a whole grid.
		void Record(Burst& a_burst, const Frame& a_frame)
		{
			auto& watch = a_burst.watchState;
			if (!watch.recordGrid) {
				const auto folder = a_burst.directory / "record";
				std::error_code error;
				std::filesystem::create_directories(folder, error);
				watch.recordGrid = std::make_unique<std::ofstream>(folder / "grid.bin", std::ios::binary | std::ios::trunc);
				watch.recordFrames = std::make_unique<std::ofstream>(folder / "frames.jsonl", std::ios::trunc);
				*watch.recordFrames << json{ { "cells", { kCellsX, kCellsY } }, { "width", a_burst.width }, { "height", a_burst.height } }.dump() << '\n';
			}
			watch.recordGrid->write(reinterpret_cast<const char*>(a_frame.grid.data()), static_cast<std::streamsize>(a_frame.grid.size() * sizeof(std::uint16_t)));
			*watch.recordFrames << json{ { "grid", watch.recorded },
				{ "index", a_frame.index },
				{ "present", a_frame.frame.present },
				{ "render_frame", a_frame.frame.renderFrame },
				{ "snapshot", a_frame.frame.snapshot },
				{ "renders_of_snapshot", a_frame.frame.rendersOfSnapshot },
				{ "repeat", a_frame.frame.repeat },
				{ "t_ms", a_frame.timeMs },
				{ "source_changes", a_frame.sourceChanges },
				{ "camera", a_frame.camera } }
									   .dump()
			                    << '\n';
			++watch.recorded;
			watch.recordGrid->flush();
			watch.recordFrames->flush();
		}
	}

	std::optional<WatchEvent> Observe(Burst& a_burst, WatchFrame&& a_frame)
	{
		auto& watch = a_burst.watchState;
		auto& window = watch.window;
		// A source change (the HUD shown or hidden, a menu's frame) is no flicker: the window starts again.
		if (!window.empty() && window.back().frame.sourceChanges != a_frame.frame.sourceChanges) {
			window.clear();
			watch.lastOne.reset();
		}
		if (watch.record)
			Record(a_burst, a_frame.frame);
		window.push_back(std::move(a_frame));
		if (window.size() > kWatchWindow)
			window.pop_front();
		const std::size_t n = window.size();
		if (n < 5)
			return std::nullopt;
		++watch.scored;
		const auto grid = [&](std::size_t a_index) { return window[a_index].frame.grid.data(); };
		// One frame held: n-3, between n-4 and n-2, with n-5 and n-1 around them. Two frames held: 2 and 3, between 1 and 4, with 0 and 5.
		const Tiles one = TileSpikes(grid(n - 5), grid(n - 4), { grid(n - 3) }, grid(n - 2), grid(n - 1));
		std::optional<Tiles> two;
		if (n == kWatchWindow)
			two = TileSpikes(grid(0), grid(1), { grid(2), grid(3) }, grid(4), grid(5));

		// A tile's event, as flicker.py counts them: a one-frame spike over the threshold, or a two-frame hold over it whose frames are
		// not one-frame spikes themselves (a one-frame spike also scores, at half, as a hold that includes it).
		const float threshold = watch.threshold;
		WatchEvent event;
		std::uint32_t worstTile = 0;
		float worst = 0.0f;
		std::uint32_t worstHold = 1;
		for (std::uint32_t t = 0; t < one.size(); ++t) {
			float value = one[t];
			std::uint32_t hold = 1;
			if (two && one[t] <= threshold && (!watch.lastOne || (*watch.lastOne)[t] <= threshold) && (*two)[t] > value) {
				value = (*two)[t];
				hold = 2;
			}
			if (value > threshold)
				++event.tilesOver;
			if (value > threshold * 0.5f)
				++event.tilesHalf;
			if (value > worst) {
				worst = value;
				worstTile = t;
				worstHold = hold;
			}
		}
		watch.lastOne = one;

		const auto& newest = window.back().frame;
		// Every 600 frames (ten seconds at 60), so the spikes left out for the camera show up in a short run.
		if (watch.scored % 600 == 0) {
			logger::info("[TEST] flicker watch {}: {} frames scored, {} events ({} with PNGs), worst spike {:.1f} (event {}), {} spikes while the camera moved back and {} while it moved fast, {} captures skipped, {} source changes",
				a_burst.directory.filename().string(), watch.scored, watch.events, watch.saved, watch.worst, watch.worstEvent, watch.cameraEvents,
				watch.movingEvents, a_burst.skippedTotal, newest.sourceChanges);
		}
		if (worst <= threshold)
			return std::nullopt;

		event.spike = worst;
		event.hold = worstHold;
		event.tile = worstTile;
		if (worstHold == 1)
			event.window = { n - 5, n - 4, n - 3, n - 2, n - 1 };
		else
			event.window = { 0, 1, 2, 3, 4, 5 };
		// Luma alone cannot tell a camera that shook back from flicker, nor, under a fast camera, texture that happened to line up across
		// the frames: such spikes are counted apart and not reported. Fast is over 2 game units or about 20 pixels of turn a frame.
		constexpr float kFast = 0.02f;
		for (std::size_t i = 1; i < event.window.size(); ++i)
			event.cameraMotion = std::max(event.cameraMotion, CameraDistance(window[event.window[i - 1]].frame.camera, window[event.window[i]].frame.camera));
		if (CameraReturned(window, event.window)) {
			++watch.cameraEvents;
			return std::nullopt;
		}
		if (event.cameraMotion > kFast) {
			++watch.movingEvents;
			return std::nullopt;
		}
		event.number = ++watch.events;
		for (std::size_t i = 1; i < event.window.size(); ++i) {
			if (window[event.window[i]].frame.frame.present != window[event.window[i - 1]].frame.frame.present + 1)
				event.consecutive = false;
		}
		event.save = watch.saved < watch.maxSaved && (watch.saved == 0 || newest.index >= watch.lastSavedIndex + watch.quietFrames);
		if (event.save) {
			++watch.saved;
			watch.lastSavedIndex = newest.index;
		}
		if (worst > watch.worst) {
			watch.worst = worst;
			watch.worstEvent = event.number;
		}
		return event;
	}

	std::filesystem::path EventPng(const Burst& a_burst, const WatchEvent& a_event, std::size_t a_involved)
	{
		const auto& frame = a_burst.watchState.window[a_event.window[a_involved]].frame;
		return a_burst.directory / fmt::format("e{:04}", a_event.number) / fmt::format("{}-p{}.png", Role(a_event, a_involved), frame.frame.present);
	}

	void RecordEvent(Burst& a_burst, const WatchEvent& a_event)
	{
		const auto& window = a_burst.watchState.window;
		const std::uint32_t tx = a_event.tile % kTilesX, ty = a_event.tile / kTilesX;
		const std::uint32_t width = a_burst.width ? a_burst.width : kCellsX * 8, height = a_burst.height ? a_burst.height : kCellsY * 8;
		const std::uint32_t x0 = tx * kTileCells * width / kCellsX, x1 = std::min(width, (tx + 1) * kTileCells * width / kCellsX);
		const std::uint32_t y0 = ty * kTileCells * height / kCellsY, y1 = std::min(height, (ty + 1) * kTileCells * height / kCellsY);
		json frames = json::array();
		std::string presents;
		for (std::size_t i = 0; i < a_event.window.size(); ++i) {
			const auto& frame = window[a_event.window[i]].frame;
			presents += fmt::format("{}{} {}{}", presents.empty() ? "" : ", ", Role(a_event, i), frame.frame.present, frame.frame.repeat ? " (repeat)" : "");
			json entry = { { "role", Role(a_event, i) },
				{ "index", frame.index },
				{ "present", frame.frame.present },
				{ "render_frame", frame.frame.renderFrame },
				{ "snapshot", frame.frame.snapshot },
				{ "renders_of_snapshot", frame.frame.rendersOfSnapshot },
				{ "repeat", frame.frame.repeat },
				{ "t_ms", frame.timeMs } };
			if (a_event.save)
				entry["png"] = std::filesystem::relative(EventPng(a_burst, a_event, i), a_burst.directory).generic_string();
			frames.push_back(std::move(entry));
		}
		const json line = { { "event", a_event.number },
			{ "spike", a_event.spike },
			{ "hold", a_event.hold },
			{ "x", { x0, x1 } },
			{ "y", { y0, y1 } },
			{ "tiles_over", a_event.tilesOver },
			{ "tiles_half", a_event.tilesHalf },
			{ "consecutive", a_event.consecutive },
			{ "camera_motion", a_event.cameraMotion },
			{ "saved", a_event.save },
			{ "frames", std::move(frames) } };
		std::ofstream(a_burst.directory / "events.jsonl", std::ios::app) << line.dump() << '\n';
		logger::info("[TEST] flicker watch {}: event {}: spike {:.1f} held {} frame{} at x {}-{} y {}-{}, {} tiles over {:.0f}, {} over half, camera motion {:.3f}; {}{}{}",
			a_burst.directory.filename().string(), a_event.number, a_event.spike, a_event.hold, a_event.hold == 1 ? "" : "s", x0, x1, y0, y1, a_event.tilesOver,
			a_burst.watchState.threshold, a_event.tilesHalf, a_event.cameraMotion, presents, a_event.consecutive ? "" : "; not consecutive Presents",
			a_event.save ? fmt::format("; PNGs in e{:04}", a_event.number) : std::string("; no PNGs"));
		// The upscale's steps in each of the event's render frames (ORGUpscaling::Trace).
		for (std::size_t i = 0; i < a_event.window.size(); ++i)
			logger::info("[TEST] flicker watch {}: event {}: {} upscale trace: {}", a_burst.directory.filename().string(), a_event.number, Role(a_event, i),
				ORGUpscaling::DescribeFrame(window[a_event.window[i]].frame.frame.renderFrame));
	}

	double NowMs()
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
}
