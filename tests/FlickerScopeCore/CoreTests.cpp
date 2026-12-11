// FlickerScope::Core's gates on synthetic readbacks, and `--replay <features.bin>`: a run's feature dump fed through the gates again.

#include "FlickerScope/Core.h"

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using namespace FlickerScope::Core;

namespace
{
	int failures = 0;

	void Check(bool a_ok, const char* a_what, int a_line)
	{
		if (!a_ok) {
			std::printf("FAIL line %d: %s\n", a_line, a_what);
			++failures;
		}
	}
#define CHECK(x) Check((x), #x, __LINE__)

	Layout TestLayout()
	{
		Layout layout;
		layout.analysisWidth = 960;
		layout.analysisHeight = 544;
		layout.cellPx = 8;
		layout.cellsX = 120;
		layout.cellsY = 68;
		layout.displayWidth = 1920;
		layout.displayHeight = 1088;
		layout.maxHold = 3;
		return layout;
	}

	FrameIds Ids(std::uint64_t a_serial)
	{
		FrameIds ids;
		ids.serial = a_serial;
		ids.present = static_cast<std::uint32_t>(1000 + a_serial);
		ids.renderFrame = 5000 + a_serial;
		ids.snapshot = 9000 + a_serial;
		ids.pathKey = static_cast<std::int64_t>(a_serial);
		ids.valid = true;
		return ids;
	}

	FrameStats Stats(float a_luma, bool a_tested = true)
	{
		FrameStats stats;
		stats.meanLuma = a_luma;
		stats.histogram[static_cast<std::size_t>(a_luma * 15.99f)] = 0.5f;
		stats.histogram[0] += 0.5f;
		for (std::size_t i = 0; i < stats.grid.size(); ++i)
			stats.grid[i] = a_luma + 0.01f * static_cast<float>(i % 7);
		stats.validCells = 120 * 68;
		stats.tested = a_tested;
		return stats;
	}

	Cell MakeCell(std::uint32_t a_x, std::uint32_t a_y, float a_ratio, std::uint32_t a_hold = 1)
	{
		Cell cell;
		cell.x = a_x;
		cell.y = a_y;
		cell.hold = a_hold;
		cell.threshold = 0.05f;
		cell.score = 0.05f * a_ratio;
		cell.validFraction = 1.0f;
		cell.lumaShare = 0.8f;
		return cell;
	}

	/** @brief Feeds frames 0..a_last with flat stats, calling a_cells for each frame's cells; collects the events. */
	std::vector<Event> Run(Gates& a_gates, std::uint64_t a_last, const std::function<float(std::uint64_t)>& a_luma,
		const std::function<std::vector<Cell>(std::uint64_t)>& a_cells)
	{
		std::vector<Event> all;
		for (std::uint64_t t = 0; t <= a_last; ++t) {
			auto events = a_gates.Feed(Ids(t), Stats(a_luma(t)), a_cells(t));
			all.insert(all.end(), events.begin(), events.end());
		}
		auto rest = a_gates.Flush();
		all.insert(all.end(), rest.begin(), rest.end());
		return all;
	}

	void TestDecode()
	{
		const auto layout = TestLayout();
		std::vector<std::uint32_t> words(kHeaderWords + 2 * kItemWords, 0);
		words[kCount] = 2;
		words[kStamp] = 7;
		words[kPixels] = 100;
		words[kLumaSum] = 255 * 50;
		words[kDarkPixels] = 10;
		words[kHistogram + 3] = 100;
		words[kGrid] = 255 * 4;
		words[kGridCount] = 4;
		words[kValidCells] = 900;
		words[kRawFlagged] = 3;
		words[kTested] = 1;
		auto* item = words.data() + kHeaderWords;
		item[kItemCell] = (5u << 16) | 9u;
		item[kItemPacked] = 2u | (255u << 8) | (128u << 16) | (1u << 24);
		item[kItemScore] = std::bit_cast<std::uint32_t>(0.25f);
		item[kItemThreshold] = std::bit_cast<std::uint32_t>(0.05f);
		item += kItemWords;
		item[kItemCell] = (500u << 16) | 9u;  // outside the layout: dropped
		FrameStats stats;
		std::vector<Cell> cells;
		CHECK(Decode(words, 1024, layout, stats, cells));
		CHECK(cells.size() == 1);
		CHECK(cells[0].x == 9 && cells[0].y == 5 && cells[0].hold == 2 && cells[0].suspect);
		CHECK(cells[0].score == 0.25f);
		CHECK(stats.meanLuma > 0.49f && stats.meanLuma < 0.51f);
		CHECK(stats.darkFraction == 0.1f);
		CHECK(stats.histogram[3] == 1.0f);
		CHECK(stats.grid[0] == 1.0f);
		CHECK(stats.tested && !stats.overflow);
		std::vector<std::uint32_t> shortWords(10);
		CHECK(!Decode(shortWords, 1024, layout, stats, cells));
	}

	void TestLocal()
	{
		Gates gates(TestLayout(), Tuning{});
		// Frame 20's readback tests the hold starting at 16: three adjacent cells.
		const auto events = Run(gates, 40, [](std::uint64_t) { return 0.4f; }, [](std::uint64_t t) {
			std::vector<Cell> cells;
			if (t == 20) {
				cells.push_back(MakeCell(10, 10, 2.0f, 2));
				cells.push_back(MakeCell(11, 10, 1.5f));
				cells.push_back(MakeCell(11, 11, 1.2f));
				cells.push_back(MakeCell(50, 50, 1.5f));  // weak and alone: dropped
				cells.push_back(MakeCell(80, 30, 4.0f));  // strong and alone: kept
			}
			return cells; });
		CHECK(events.size() == 2);
		if (events.size() == 2) {
			const auto& e = events[0];
			CHECK(e.kind == "local");
			CHECK(e.hold == 2);
			CHECK(e.cellCount == 3);
			CHECK(e.cells.x0 == 10 && e.cells.x1 == 12 && e.cells.y0 == 10 && e.cells.y1 == 12);
			CHECK(e.rectPx[0] == 160 && e.rectPx[2] == 32);
			CHECK(e.testSerial == 16);
			CHECK(e.frames.size() == 6);
			CHECK(e.frames[0].role == "before2" && e.frames[0].ids.serial == 14);
			CHECK(e.frames[3].role == "hold2" && e.frames[3].ids.serial == 17);
			CHECK(e.frames[5].role == "after2" && e.frames[5].ids.serial == 19);
			CHECK(events[1].cellCount == 1);
			const auto json = ToJson(e, "scene");
			CHECK(json.find("\"kind\":\"local\"") != std::string::npos);
			CHECK(json.find("\"role\":\"hold1\"") != std::string::npos);
			CHECK(json.front() == '{' && json.back() == '}');
		}
		CHECK(gates.Count().droppedArea == 1);
	}

	void TestPeriodic()
	{
		Gates gates(TestLayout(), Tuning{});
		const auto events = Run(gates, 80, [](std::uint64_t) { return 0.4f; }, [](std::uint64_t t) {
			std::vector<Cell> cells;
			if (t == 20 || t == 30 || t == 75)
				cells.push_back(MakeCell(10, 10, 4.0f));
			return cells; });
		// The second fires 10 frames after the first: periodic. The third, 45 after the second: reported.
		CHECK(events.size() == 2);
		CHECK(gates.Count().droppedPeriodic == 1);
	}

	void TestFlashAndRamp()
	{
		{
			Gates gates(TestLayout(), Tuning{});
			// Frame 30 is bright: the readback of 30 + 4 = 34 tests the hold starting at 30.
			const auto events = Run(gates, 50, [](std::uint64_t t) { return t == 30 ? 0.9f : 0.4f; }, [](std::uint64_t t) {
				std::vector<Cell> cells;
				if (t == 34)
					for (std::uint32_t x = 0; x < 120; ++x)
						cells.push_back(MakeCell(x, 0, 3.0f));
				return cells; });
			CHECK(events.size() == 1);
			if (!events.empty()) {
				CHECK(events[0].kind == "flash");
				CHECK(events[0].hold == 1);
				CHECK(events[0].testSerial == 30);
			}
		}
		{
			Gates gates(TestLayout(), Tuning{});
			// An exposure ramp moves one way: no flash.
			const auto events = Run(gates, 60, [](std::uint64_t t) { return 0.2f + 0.01f * static_cast<float>(t); }, [](std::uint64_t) { return std::vector<Cell>{}; });
			CHECK(events.empty());
		}
	}

	void TestBlank()
	{
		Gates gates(TestLayout(), Tuning{});
		std::vector<Event> all;
		for (std::uint64_t t = 0; t <= 50; ++t) {
			auto stats = Stats(0.4f);
			if (t == 30 || t == 31) {
				stats.meanLuma = 0.0f;
				stats.darkFraction = 1.0f;
			}
			auto events = gates.Feed(Ids(t), stats, {});
			all.insert(all.end(), events.begin(), events.end());
		}
		CHECK(all.size() == 1);
		if (!all.empty()) {
			CHECK(all[0].kind == "blank");
			CHECK(all[0].hold == 2);
			CHECK(all[0].testSerial == 30);
		}
	}

	/** @brief Local cells in windows whose baselines hold a blank frame are dropped; a local event clear of it stays. */
	void TestBaseline()
	{
		Gates gates(TestLayout(), Tuning{});
		std::vector<Event> all;
		for (std::uint64_t t = 0; t <= 60; ++t) {
			auto stats = Stats(0.4f);
			if (t == 30 || t == 31) {
				stats.meanLuma = 0.0f;
				stats.darkFraction = 1.0f;
			}
			std::vector<Cell> cells;
			// The readback of t tests the window starting at t - 4.
			if (t == 36)  // window 32: b = 31 is blank
				cells = { MakeCell(10, 10, 3.0f, 2), MakeCell(11, 10, 3.0f, 2) };
			if (t == 32)  // window 28, hold 1: a = 29, after2 = 30 is blank
				cells = { MakeCell(40, 20, 3.0f, 1), MakeCell(41, 20, 3.0f, 1) };
			if (t == 48)  // window 44: clear
				cells = { MakeCell(70, 30, 3.0f, 1), MakeCell(71, 30, 3.0f, 1) };
			auto events = gates.Feed(Ids(t), stats, cells);
			all.insert(all.end(), events.begin(), events.end());
		}
		auto rest = gates.Flush();
		all.insert(all.end(), rest.begin(), rest.end());
		CHECK(all.size() == 2);
		CHECK(gates.Count().droppedBaseline == 2);
		if (all.size() == 2) {
			CHECK(all[0].kind == "blank" && all[0].testSerial == 30);
			CHECK(all[1].kind == "local" && all[1].testSerial == 44);
		}
	}

	/** @brief Components of one window two cells apart are one event; one far from them stays its own. */
	void TestAssociation()
	{
		Gates gates(TestLayout(), Tuning{});
		const auto events = Run(gates, 40, [](std::uint64_t) { return 0.4f; }, [](std::uint64_t t) {
			std::vector<Cell> cells;
			if (t == 20) {
				cells.push_back(MakeCell(10, 10, 2.0f));
				cells.push_back(MakeCell(10, 11, 2.0f));
				cells.push_back(MakeCell(13, 10, 2.0f));  // two empty columns from the first: merged
				cells.push_back(MakeCell(13, 11, 2.0f));
				cells.push_back(MakeCell(30, 30, 2.0f));
				cells.push_back(MakeCell(30, 31, 2.0f));
			}
			return cells; });
		CHECK(events.size() == 2);
		if (events.size() == 2) {
			CHECK(events[0].cellCount == 4 && events[0].cells.x0 == 10 && events[0].cells.x1 == 14);
			CHECK(events[1].cellCount == 2);
		}
	}

	void TestWidespread()
	{
		Gates gates(TestLayout(), Tuning{});
		std::vector<Event> all;
		for (std::uint64_t t = 0; t <= 30; ++t) {
			auto stats = Stats(0.4f);
			std::vector<Cell> cells;
			if (t == 20) {
				stats.rawFlagged = 4000;
				for (std::uint32_t x = 0; x < 100; ++x)
					cells.push_back(MakeCell(x, 5, 2.0f));
			}
			auto events = gates.Feed(Ids(t), stats, cells);
			all.insert(all.end(), events.begin(), events.end());
		}
		CHECK(all.size() == 1);
		if (!all.empty())
			CHECK(all[0].kind == "widespread");
	}

	void TestKeys()
	{
		CHECK(EventId(100, 0.5f, 0.5f, "local") == EventId(103, 0.52f, 0.51f, "local"));
		CHECK(EventId(100, 0.5f, 0.5f, "local") != EventId(100, 0.5f, 0.5f, "flash"));
		std::vector<float> grid(kGridX * kGridY, 0.0f);
		for (std::uint32_t x = 0; x < kGridX; ++x)
			grid[x] = static_cast<float>(x);
		CHECK(DHash(grid) == 0xFFull);
		CHECK(Hamming(0xFFull, 0x0Full) == 4);
	}

	/** @brief `--replay <features.bin> [key=value]...`: the Tuning keys minArea, strongRatio, minRatio, strongSpike, mergeGap, isolation. */
	int Replay(const char* a_path, int a_argc, char** a_argv)
	{
		Tuning tuning;
		for (int i = 0; i < a_argc; ++i) {
			const std::string arg = a_argv[i];
			const auto eq = arg.find('=');
			const std::string key = arg.substr(0, eq);
			const double value = eq == std::string::npos ? 0.0 : std::atof(arg.c_str() + eq + 1);
			if (key == "minArea")
				tuning.minArea = static_cast<std::uint32_t>(value);
			else if (key == "strongRatio")
				tuning.strongRatio = static_cast<float>(value);
			else if (key == "minRatio")
				tuning.minRatio = static_cast<float>(value);
			else if (key == "strongSpike")
				tuning.strongSpike = static_cast<float>(value);
			else if (key == "mergeGap")
				tuning.mergeGap = static_cast<std::uint32_t>(value);
			else if (key == "isolation")
				tuning.isolationFrames = static_cast<std::uint32_t>(value);
			else {
				std::printf("unknown tuning key %s\n", key.c_str());
				return 2;
			}
		}
		std::ifstream in(a_path, std::ios::binary);
		FrameIds ids;
		std::vector<std::uint32_t> words;
		if (!in || !ReadRecord(in, ids, words) || words.size() < 9) {
			std::printf("%s: no layout record\n", a_path);
			return 2;
		}
		Layout layout{ words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7] };
		const std::uint32_t capacity = words[8];
		Gates gates(layout, tuning);
		FrameStats stats;
		std::vector<Cell> cells;
		while (ReadRecord(in, ids, words)) {
			if (!Decode(words, capacity, layout, stats, cells))
				continue;
			for (const auto& event : gates.Feed(ids, stats, cells))
				std::printf("%s\n", ToJson(event, "replay").c_str());
		}
		for (const auto& event : gates.Flush())
			std::printf("%s\n", ToJson(event, "replay").c_str());
		const auto& c = gates.Count();
		std::printf("frames %llu tested %llu cells %llu components %llu dropped-area %llu periodic %llu baseline %llu events %llu\n",
			static_cast<unsigned long long>(c.frames), static_cast<unsigned long long>(c.tested), static_cast<unsigned long long>(c.cells),
			static_cast<unsigned long long>(c.components), static_cast<unsigned long long>(c.droppedArea), static_cast<unsigned long long>(c.droppedPeriodic),
			static_cast<unsigned long long>(c.droppedBaseline), static_cast<unsigned long long>(c.events));
		return 0;
	}
}

int main(int argc, char** argv)
{
	if (argc >= 3 && std::strcmp(argv[1], "--replay") == 0)
		return Replay(argv[2], argc - 3, argv + 3);
	TestDecode();
	TestLocal();
	TestPeriodic();
	TestFlashAndRamp();
	TestBlank();
	TestWidespread();
	TestBaseline();
	TestAssociation();
	TestKeys();
	std::printf(failures ? "%d failures\n" : "all passed\n", failures);
	return failures ? 1 : 0;
}
