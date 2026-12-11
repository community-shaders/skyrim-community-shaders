#include "FlickerScope/Core.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <istream>
#include <ostream>

namespace FlickerScope::Core
{
	namespace
	{
		float AsFloat(std::uint32_t a_word)
		{
			return std::bit_cast<float>(a_word);
		}
	}

	bool Decode(std::span<const std::uint32_t> a_words, std::uint32_t a_capacity, const Layout& a_layout, FrameStats& a_stats, std::vector<Cell>& a_cells)
	{
		a_cells.clear();
		if (a_words.size() < kHeaderWords)
			return false;
		a_stats = {};
		const auto pixels = (std::max)(a_words[kPixels], 1u);
		a_stats.meanLuma = static_cast<float>(a_words[kLumaSum]) / 255.0f / static_cast<float>(pixels);
		a_stats.darkFraction = static_cast<float>(a_words[kDarkPixels]) / static_cast<float>(pixels);
		for (std::uint32_t i = 0; i < kHistogramBins; ++i)
			a_stats.histogram[i] = static_cast<float>(a_words[kHistogram + i]) / static_cast<float>(pixels);
		for (std::uint32_t i = 0; i < kGridX * kGridY; ++i) {
			const auto count = a_words[kGridCount + i];
			a_stats.grid[i] = count ? static_cast<float>(a_words[kGrid + i]) / 255.0f / static_cast<float>(count) : 0.0f;
		}
		a_stats.validCells = a_words[kValidCells];
		a_stats.rawFlagged = a_words[kRawFlagged];
		a_stats.listed = a_words[kCount];
		a_stats.overflow = a_words[kCount] > a_capacity;
		a_stats.tested = a_words[kTested] != 0;
		const std::uint32_t items = (std::min)({ a_words[kCount], a_capacity, static_cast<std::uint32_t>((a_words.size() - kHeaderWords) / kItemWords) });
		a_cells.reserve(items);
		for (std::uint32_t i = 0; i < items; ++i) {
			const auto* item = a_words.data() + kHeaderWords + std::size_t(i) * kItemWords;
			Cell cell;
			cell.x = item[kItemCell] & 0xFFFFu;
			cell.y = item[kItemCell] >> 16;
			if (cell.x >= a_layout.cellsX || cell.y >= a_layout.cellsY)
				continue;
			const auto packed = item[kItemPacked];
			cell.hold = (std::clamp)(packed & 0xFu, 1u, kMaxHold);
			cell.validFraction = static_cast<float>((packed >> 8) & 0xFFu) / 255.0f;
			cell.lumaShare = static_cast<float>((packed >> 16) & 0xFFu) / 255.0f;
			cell.suspect = ((packed >> 24) & 1u) != 0;
			cell.nearHold = ((packed >> 25) & 1u) != 0;
			cell.score = AsFloat(item[kItemScore]);
			cell.threshold = AsFloat(item[kItemThreshold]);
			cell.noise = AsFloat(item[kItemNoise]);
			cell.residualMv = AsFloat(item[kItemResidualMv]);
			cell.residualCam = AsFloat(item[kItemResidualCam]);
			cell.blink = AsFloat(item[kItemBlink]);
			a_cells.push_back(cell);
		}
		return true;
	}

	std::uint64_t DHash(std::span<const float> a_grid)
	{
		std::uint64_t hash = 0;
		if (a_grid.size() < kGridX * kGridY)
			return 0;
		for (std::uint32_t y = 0; y < kGridY; ++y)
			for (std::uint32_t x = 0; x + 1 < kGridX; ++x)
				if (a_grid[y * kGridX + x] < a_grid[y * kGridX + x + 1])
					hash |= 1ull << (y * 8 + x);
		return hash;
	}

	std::uint32_t Hamming(std::uint64_t a_left, std::uint64_t a_right)
	{
		return static_cast<std::uint32_t>(std::popcount(a_left ^ a_right));
	}

	std::uint64_t EventId(std::int64_t a_pathKey, float a_centerX, float a_centerY, std::string_view a_kind)
	{
		std::uint64_t hash = 1469598103934665603ull;
		const auto mix = [&hash](const void* a_data, std::size_t a_size) {
			const auto* bytes = static_cast<const std::uint8_t*>(a_data);
			for (std::size_t i = 0; i < a_size; ++i) {
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		};
		const std::int64_t quantized = a_pathKey >= 0 ? a_pathKey / 8 : -((-a_pathKey + 7) / 8);
		const auto gx = static_cast<std::int32_t>((std::clamp)(a_centerX, 0.0f, 0.9999f) * 16.0f);
		const auto gy = static_cast<std::int32_t>((std::clamp)(a_centerY, 0.0f, 0.9999f) * 9.0f);
		mix(&quantized, sizeof(quantized));
		mix(&gx, sizeof(gx));
		mix(&gy, sizeof(gy));
		mix(a_kind.data(), a_kind.size());
		return hash;
	}

	namespace
	{
		std::string Escape(std::string_view a_text)
		{
			std::string out;
			out.reserve(a_text.size());
			for (const char c : a_text) {
				if (c == '"' || c == '\\') {
					out.push_back('\\');
					out.push_back(c);
				} else if (static_cast<unsigned char>(c) < 0x20)
					out += std::format("\\u{:04x}", static_cast<unsigned>(c));
				else
					out.push_back(c);
			}
			return out;
		}

		/** @brief A float as JSON: non-finite values are written as 0. */
		std::string Num(float a_value, int a_digits = 4)
		{
			if (!std::isfinite(a_value))
				return "0";
			return std::format("{:.{}f}", a_value, a_digits);
		}
	}

	std::string ToJson(const Event& a_event, std::string_view a_instance)
	{
		std::string out;
		out.reserve(512);
		out += std::format("{{\"id\":\"{:016x}\",\"instance\":\"{}\",\"kind\":\"{}\",\"hold\":{},\"spike\":{},\"ratio_over_floor\":{},", a_event.id, Escape(a_instance),
			Escape(a_event.kind), a_event.hold, Num(a_event.spike), Num(a_event.ratioOverFloor, 3));
		out += std::format("\"rect_px\":[{},{},{},{}],\"rect_norm\":[{},{},{},{}],\"cells\":{},", a_event.rectPx[0], a_event.rectPx[1], a_event.rectPx[2], a_event.rectPx[3],
			Num(a_event.rectNorm[0]), Num(a_event.rectNorm[1]), Num(a_event.rectNorm[2]), Num(a_event.rectNorm[3]), a_event.cellCount);
		out += "\"frames\":[";
		for (std::size_t i = 0; i < a_event.frames.size(); ++i) {
			const auto& frame = a_event.frames[i];
			out += std::format("{}{{\"role\":\"{}\",\"present\":{},\"render_frame\":{},\"snapshot\":{},\"serial\":{}{}}}", i ? "," : "", Escape(frame.role), frame.ids.present,
				frame.ids.renderFrame, frame.ids.snapshot, frame.ids.serial, frame.ids.valid ? "" : ",\"missing\":true");
		}
		out += "],";
		out += std::format("\"test_serial\":{},\"path_key\":{},\"eye\":[{},{},{}],\"dhash_b\":\"{:016x}\",\"dhash_a\":\"{:016x}\",", a_event.testSerial, a_event.pathKey,
			Num(a_event.eye[0], 1), Num(a_event.eye[1], 1), Num(a_event.eye[2], 1), a_event.dhashB, a_event.dhashA);
		out += std::format("\"luma_vs_structure\":{},\"reprojection_suspect\":{},\"valid_fraction\":{}", Num(a_event.lumaShare, 3), a_event.suspect ? "true" : "false",
			Num(a_event.validFraction, 3));
		out += std::format(",\"near_hold\":{}", a_event.nearHold ? "true" : "false");
		if (!a_event.crop.empty())
			out += std::format(",\"crop\":\"{}\"", Escape(a_event.crop));
		out += '}';
		return out;
	}

	bool Blank(const FrameStats& a_stats, const Tuning& a_tuning)
	{
		if (a_stats.meanLuma < a_tuning.blankLuma || a_stats.darkFraction >= a_tuning.blankDark)
			return true;
		return *std::ranges::max_element(a_stats.histogram) >= a_tuning.blankFlat;
	}

	Gates::Gates(const Layout& a_layout, const Tuning& a_tuning) :
		layout(a_layout), tuning(a_tuning), lastFired(std::size_t(a_layout.cellsX) * a_layout.cellsY, kNever)
	{
		layout.maxHold = (std::clamp)(layout.maxHold, 1u, kMaxHold);
	}

	const Gates::Seen* Gates::Find(std::uint64_t a_serial) const
	{
		const auto found = history.find(a_serial);
		return found == history.end() ? nullptr : &found->second;
	}

	std::vector<EventFrame> Gates::Frames(std::uint64_t a_start, std::uint32_t a_hold)
	{
		std::vector<EventFrame> frames;
		const auto add = [&](std::string a_role, std::uint64_t a_serial) {
			EventFrame frame{ std::move(a_role), {} };
			if (const auto* seen = Find(a_serial))
				frame.ids = seen->ids;
			else {
				frame.ids.serial = a_serial;
				++counters.gaps;
			}
			frames.push_back(std::move(frame));
		};
		add("before2", a_start - 2);
		add("before", a_start - 1);
		for (std::uint32_t i = 0; i < a_hold; ++i)
			add(std::format("hold{}", i + 1), a_start + i);
		add("after", a_start + a_hold);
		add("after2", a_start + a_hold + 1);
		return frames;
	}

	std::optional<Event> Gates::Global(std::uint64_t a_start)
	{
		const auto* before2 = Find(a_start - 2);
		const auto* before = Find(a_start - 1);
		if (!before || !before2)
			return std::nullopt;
		std::optional<Event> best;
		for (std::uint32_t hold = 1; hold <= layout.maxHold; ++hold) {
			const auto* after = Find(a_start + hold);
			const auto* after2 = Find(a_start + hold + 1);
			if (!after || !after2)
				break;
			std::vector<const Seen*> held;
			for (std::uint32_t i = 0; i < hold; ++i)
				if (const auto* seen = Find(a_start + i))
					held.push_back(seen);
			if (held.size() != hold)
				break;
			// Blank: every held frame blank, both baselines not.
			if (!Blank(before->stats, tuning) && !Blank(after->stats, tuning) &&
				std::ranges::all_of(held, [&](const Seen* a_seen) { return Blank(a_seen->stats, tuning); })) {
				Event event;
				event.kind = "blank";
				event.hold = hold;
				event.spike = before->stats.meanLuma;
				event.ratioOverFloor = 1.0f;
				return event;
			}
			// Flash: the return-to-baseline test on the frame's mean luma (BT.1702's flash is a whole-frame luma swing).
			const float b = before->stats.meanLuma, a = after->stats.meanLuma;
			float spike = 1e9f;
			for (const auto* seen : held)
				spike = (std::min)(spike, (std::min)(std::abs(seen->stats.meanLuma - b), std::abs(seen->stats.meanLuma - a)));
			const float unsteady = (std::max)(std::abs(b - before2->stats.meanLuma), std::abs(after2->stats.meanLuma - a));
			spike -= std::abs(b - a) + unsteady;
			if (spike > tuning.flashSpike && (!best || spike > best->spike)) {
				Event event;
				event.kind = "flash";
				event.hold = hold;
				event.spike = spike;
				event.ratioOverFloor = spike / tuning.flashSpike;
				best = event;
			}
		}
		return best;
	}

	void Gates::Finish(Event& a_event, std::uint64_t a_start)
	{
		a_event.testSerial = a_start;
		a_event.frames = Frames(a_start, a_event.hold);
		const auto* start = Find(a_start);
		a_event.pathKey = start ? start->ids.pathKey : 0;
		a_event.eye = start ? start->ids.eye : std::array<float, 3>{};
		const auto* before = Find(a_start - 1);
		const auto* after = Find(a_start + a_event.hold);
		a_event.dhashB = before ? DHash(before->stats.grid) : 0;
		a_event.dhashA = after ? DHash(after->stats.grid) : 0;
		const float cellW = static_cast<float>(layout.cellPx) * static_cast<float>(layout.displayWidth) / static_cast<float>((std::max)(layout.analysisWidth, 1u));
		const float cellH = static_cast<float>(layout.cellPx) * static_cast<float>(layout.displayHeight) / static_cast<float>((std::max)(layout.analysisHeight, 1u));
		const auto x0 = (std::min)(static_cast<std::uint32_t>(a_event.cells.x0 * cellW), layout.displayWidth);
		const auto y0 = (std::min)(static_cast<std::uint32_t>(a_event.cells.y0 * cellH), layout.displayHeight);
		const auto x1 = (std::min)(static_cast<std::uint32_t>(std::ceil(a_event.cells.x1 * cellW)), layout.displayWidth);
		const auto y1 = (std::min)(static_cast<std::uint32_t>(std::ceil(a_event.cells.y1 * cellH)), layout.displayHeight);
		a_event.rectPx = { x0, y0, x1 - x0, y1 - y0 };
		const float w = static_cast<float>((std::max)(layout.displayWidth, 1u)), h = static_cast<float>((std::max)(layout.displayHeight, 1u));
		a_event.rectNorm = { x0 / w, y0 / h, (x1 - x0) / w, (y1 - y0) / h };
		a_event.id = EventId(a_event.pathKey, (x0 + x1) * 0.5f / w, (y0 + y1) * 0.5f / h, a_event.kind);
	}

	bool Gates::Covered(const Event& a_event) const
	{
		// The window: before2 to after2.
		const std::uint64_t first = a_event.testSerial >= 2 ? a_event.testSerial - 2 : 0;
		const std::uint64_t last = a_event.testSerial + a_event.hold + 1;
		auto it = covered.upper_bound(last);
		while (it != covered.begin()) {
			--it;
			if (it->second >= first)
				return true;
			if (it->first + 4ull * (layout.maxHold + 4) < first)
				break;
		}
		return false;
	}

	void Gates::Release(std::uint64_t a_start, bool a_all, std::vector<Event>& a_out)
	{
		std::vector<Event> still;
		for (auto& event : waiting) {
			if (Covered(event)) {
				++counters.droppedBaseline;
				continue;
			}
			// The last frame-level test that can cover after2 is the one starting there. Every event waits as long as the longest
			// hold's, so they leave in their tests' order.
			if (a_all || a_start > event.testSerial + layout.maxHold + 1) {
				++counters.events;
				a_out.push_back(std::move(event));
			} else
				still.push_back(std::move(event));
		}
		waiting = std::move(still);
	}

	std::vector<Event> Gates::Flush()
	{
		std::vector<Event> out;
		Release(0, true, out);
		return out;
	}

	std::vector<Event> Gates::Feed(const FrameIds& a_newest, const FrameStats& a_stats, std::span<const Cell> a_cells)
	{
		std::vector<Event> events;
		++counters.frames;
		history[a_newest.serial] = Seen{ a_newest, a_stats };
		// Keep what the next readbacks' tests can reach.
		const std::uint64_t keep = 4ull * (layout.maxHold + 4) + 8;
		while (!history.empty() && history.begin()->first + keep < a_newest.serial)
			history.erase(history.begin());
		while (!covered.empty() && covered.begin()->second + keep < a_newest.serial)
			covered.erase(covered.begin());
		if (a_newest.serial < layout.maxHold + 3)
			return events;
		const std::uint64_t start = TestSerial(a_newest.serial);
		if (a_stats.tested) {
			++counters.tested;
			counters.validCells += a_stats.validCells;
			counters.rawFlagged += a_stats.rawFlagged;
			counters.cells += a_cells.size();
			for (auto& event : Test(start, a_stats, a_cells)) {
				if (event.kind == "local")
					waiting.push_back(std::move(event));
				else {
					auto& last = covered[event.testSerial];
					last = (std::max)(last, event.testSerial + event.hold - 1);
					++counters.events;
					events.push_back(std::move(event));
				}
			}
		}
		Release(start, false, events);
		return events;
	}

	std::vector<Event> Gates::Test(std::uint64_t a_start, const FrameStats& a_stats, std::span<const Cell> a_cells)
	{
		std::vector<Event> events;
		const std::uint64_t start = a_start;
		const CellRect whole{ 0, 0, layout.cellsX, layout.cellsY };

		// Frame-level classes first: their frames flag every cell, which says nothing local.
		if (auto global = Global(start)) {
			global->cells = whole;
			global->cellCount = layout.cellsX * layout.cellsY;
			global->validFraction = 1.0f;
			Finish(*global, start);
			events.push_back(std::move(*global));
			return events;
		}
		if (a_cells.empty())
			return events;

		// Widespread: too much of the frame at once for a local cause.
		if (a_stats.overflow || (a_stats.validCells && static_cast<float>(a_stats.rawFlagged) > tuning.widespreadFraction * static_cast<float>(a_stats.validCells))) {
			Event event;
			event.kind = "widespread";
			CellRect box{ layout.cellsX, layout.cellsY, 0, 0 };
			std::uint32_t holdVotes[kMaxHold + 1]{};
			for (const auto& cell : a_cells) {
				box.x0 = (std::min)(box.x0, cell.x);
				box.y0 = (std::min)(box.y0, cell.y);
				box.x1 = (std::max)(box.x1, cell.x + 1);
				box.y1 = (std::max)(box.y1, cell.y + 1);
				event.spike = (std::max)(event.spike, cell.score);
				event.ratioOverFloor = (std::max)(event.ratioOverFloor, cell.threshold > 0 ? cell.score / cell.threshold : 0.0f);
				++holdVotes[cell.hold];
			}
			event.hold = static_cast<std::uint32_t>(std::ranges::max_element(holdVotes) - holdVotes);
			event.hold = (std::max)(event.hold, 1u);
			event.cells = box;
			event.cellCount = a_stats.rawFlagged;
			event.validFraction = a_stats.validCells ? static_cast<float>(a_stats.rawFlagged) / static_cast<float>(a_stats.validCells) : 0.0f;
			Finish(event, start);
			events.push_back(std::move(event));
			return events;
		}

		// Local: 8-connected components of the flagged cells.
		const std::uint32_t width = layout.cellsX, height = layout.cellsY;
		std::vector<std::int32_t> index(std::size_t(width) * height, -1);
		for (std::size_t i = 0; i < a_cells.size(); ++i)
			index[std::size_t(a_cells[i].y) * width + a_cells[i].x] = static_cast<std::int32_t>(i);
		std::vector<bool> visited(a_cells.size(), false);
		std::vector<std::size_t> stack, members;
		std::vector<std::vector<std::size_t>> components;
		std::vector<CellRect> boxes;
		for (std::size_t seed = 0; seed < a_cells.size(); ++seed) {
			if (visited[seed])
				continue;
			members.clear();
			stack.assign(1, seed);
			visited[seed] = true;
			while (!stack.empty()) {
				const auto current = stack.back();
				stack.pop_back();
				members.push_back(current);
				const auto& cell = a_cells[current];
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx) {
						const int nx = static_cast<int>(cell.x) + dx, ny = static_cast<int>(cell.y) + dy;
						if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= static_cast<int>(width) || ny >= static_cast<int>(height))
							continue;
						const auto neighbour = index[std::size_t(ny) * width + nx];
						if (neighbour >= 0 && !visited[neighbour]) {
							visited[neighbour] = true;
							stack.push_back(static_cast<std::size_t>(neighbour));
						}
					}
			}
			++counters.components;
			CellRect box{ width, height, 0, 0 };
			for (const auto member : members) {
				box.x0 = (std::min)(box.x0, a_cells[member].x);
				box.y0 = (std::min)(box.y0, a_cells[member].y);
				box.x1 = (std::max)(box.x1, a_cells[member].x + 1);
				box.y1 = (std::max)(box.y1, a_cells[member].y + 1);
			}
			components.push_back(members);
			boxes.push_back(box);
		}

		// Association: components of one window whose boxes come within mergeGap cells are one cause (a shadow's edges, a mesh
		// split by a branch in front of it).
		std::vector<std::size_t> group(components.size());
		for (std::size_t i = 0; i < group.size(); ++i)
			group[i] = i;
		const auto root = [&](std::size_t a_i) {
			while (group[a_i] != a_i)
				a_i = group[a_i] = group[group[a_i]];
			return a_i;
		};
		const auto gap = [](std::uint32_t a_lo0, std::uint32_t a_hi0, std::uint32_t a_lo1, std::uint32_t a_hi1) {
			return a_hi0 <= a_lo1 ? a_lo1 - a_hi0 : (a_hi1 <= a_lo0 ? a_lo0 - a_hi1 : 0u);
		};
		for (std::size_t i = 0; i < components.size(); ++i)
			for (std::size_t j = i + 1; j < components.size(); ++j)
				if (gap(boxes[i].x0, boxes[i].x1, boxes[j].x0, boxes[j].x1) <= tuning.mergeGap && gap(boxes[i].y0, boxes[i].y1, boxes[j].y0, boxes[j].y1) <= tuning.mergeGap)
					group[root(i)] = root(j);
		std::map<std::size_t, std::vector<std::size_t>> groups;
		for (std::size_t i = 0; i < components.size(); ++i) {
			auto& into = groups[root(i)];
			into.insert(into.end(), components[i].begin(), components[i].end());
		}
		for (auto& [first, merged] : groups) {
			members = std::move(merged);
			Event event;
			event.kind = "local";
			CellRect box{ width, height, 0, 0 };
			float bestRatio = -1.0f, weight = 0.0f, share = 0.0f, valid = 0.0f;
			std::uint32_t suspects = 0, nears = 0;
			bool periodic = false;
			for (const auto member : members) {
				const auto& cell = a_cells[member];
				box.x0 = (std::min)(box.x0, cell.x);
				box.y0 = (std::min)(box.y0, cell.y);
				box.x1 = (std::max)(box.x1, cell.x + 1);
				box.y1 = (std::max)(box.y1, cell.y + 1);
				const float ratio = cell.threshold > 0 ? cell.score / cell.threshold : 0.0f;
				if (ratio > bestRatio) {
					bestRatio = ratio;
					event.hold = cell.hold;
				}
				event.spike = (std::max)(event.spike, cell.score);
				weight += cell.score;
				share += cell.score * cell.lumaShare;
				valid += cell.validFraction;
				suspects += cell.suspect ? 1u : 0u;
				nears += cell.nearHold ? 1u : 0u;
				auto& last = lastFired[std::size_t(cell.y) * width + cell.x];
				if (last != kNever && last < start && start - last <= tuning.isolationFrames)
					periodic = true;
				last = start;
			}
			event.ratioOverFloor = bestRatio;
			event.cells = box;
			event.cellCount = static_cast<std::uint32_t>(members.size());
			event.lumaShare = weight > 0 ? share / weight : 0.0f;
			event.validFraction = valid / static_cast<float>(members.size());
			event.suspect = suspects * 2 > members.size();
			event.nearHold = nears * 2 > members.size();
			const bool strong = event.spike >= tuning.strongSpike;
			if (!strong && (bestRatio < tuning.minRatio || (members.size() < tuning.minArea && bestRatio < tuning.strongRatio))) {
				++counters.droppedArea;
				continue;
			}
			if (periodic) {
				++counters.droppedPeriodic;
				continue;
			}
			Finish(event, start);
			events.push_back(std::move(event));
		}
		return events;
	}

	namespace
	{
		constexpr std::uint32_t kRecordMagic = 0x31534346;  // "FCS1"

		struct RecordHead
		{
			std::uint32_t magic;
			std::uint32_t words;
			std::uint64_t serial;
			std::uint64_t renderFrame;
			std::uint64_t snapshot;
			std::int64_t pathKey;
			std::uint32_t present;
			float eye[3];
		};
	}

	void WriteRecord(std::ostream& a_out, const FrameIds& a_ids, std::span<const std::uint32_t> a_words)
	{
		RecordHead head{ kRecordMagic, static_cast<std::uint32_t>(a_words.size()), a_ids.serial, a_ids.renderFrame, a_ids.snapshot, a_ids.pathKey, a_ids.present,
			{ a_ids.eye[0], a_ids.eye[1], a_ids.eye[2] } };
		a_out.write(reinterpret_cast<const char*>(&head), sizeof(head));
		a_out.write(reinterpret_cast<const char*>(a_words.data()), static_cast<std::streamsize>(a_words.size_bytes()));
	}

	bool ReadRecord(std::istream& a_in, FrameIds& a_ids, std::vector<std::uint32_t>& a_words)
	{
		RecordHead head{};
		if (!a_in.read(reinterpret_cast<char*>(&head), sizeof(head)) || head.magic != kRecordMagic || head.words > (1u << 24))
			return false;
		a_words.resize(head.words);
		if (!a_in.read(reinterpret_cast<char*>(a_words.data()), static_cast<std::streamsize>(std::size_t(head.words) * 4)))
			return false;
		a_ids = {};
		a_ids.serial = head.serial;
		a_ids.renderFrame = head.renderFrame;
		a_ids.snapshot = head.snapshot;
		a_ids.pathKey = head.pathKey;
		a_ids.present = head.present;
		a_ids.eye = { head.eye[0], head.eye[1], head.eye[2] };
		a_ids.valid = true;
		return true;
	}
}
