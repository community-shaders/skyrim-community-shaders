#include "FlickerScope/Output.h"

#if !defined(CS_RELEASE_PROFILE)

#	include <format>

namespace FlickerScope
{
	Output::Output(Options a_options) :
		options(std::move(a_options)), gates(options.layout, options.tuning)
	{
		std::error_code error;
		std::filesystem::create_directories(options.directory, error);
		events.open(options.directory / "events.jsonl", std::ios::binary | std::ios::trunc);
		if (options.fingerprint)
			fingerprint.open(options.directory / "fingerprint.bin", std::ios::binary | std::ios::trunc);
		if (options.dumpFeatures) {
			features.open(options.directory / "features.bin", std::ios::binary | std::ios::trunc);
			// The replay's first record: the layout and the list's capacity.
			const auto& l = options.layout;
			const std::uint32_t layout[] = { l.analysisWidth, l.analysisHeight, l.cellPx, l.cellsX, l.cellsY, l.displayWidth, l.displayHeight, l.maxHold, options.capacity };
			Core::FrameIds none;
			none.serial = ~0ull;
			Core::WriteRecord(features, none, layout);
		}
		thread = std::thread([this] { Run(); });
	}

	Output::~Output()
	{
		{
			std::scoped_lock guard(lock);
			stopping = true;
		}
		wake.notify_all();
		if (thread.joinable())
			thread.join();
	}

	void Output::Push(const Core::FrameIds& a_ids, std::vector<std::uint32_t> a_words)
	{
		{
			std::scoped_lock guard(lock);
			queue.push_back({ a_ids, std::move(a_words), {} });
		}
		wake.notify_one();
	}

	void Output::PushInjected(std::string a_line)
	{
		{
			std::scoped_lock guard(lock);
			queue.push_back({ {}, {}, std::move(a_line) });
		}
		wake.notify_one();
	}

	void Output::Run()
	{
		for (;;) {
			Item item;
			{
				std::unique_lock guard(lock);
				wake.wait(guard, [this] { return stopping || !queue.empty(); });
				if (queue.empty())
					return;
				item = std::move(queue.front());
				queue.pop_front();
			}
			Handle(item);
		}
	}

	void Output::Handle(Item& a_item)
	{
		if (!a_item.injected.empty()) {
			if (!injected.is_open())
				injected.open(options.directory / "injected.jsonl", std::ios::binary | std::ios::trunc);
			injected << a_item.injected << '\n';
			injected.flush();
			return;
		}
		if (features.is_open())
			Core::WriteRecord(features, a_item.ids, a_item.words);
		Core::FrameStats frameStats;
		std::vector<Core::Cell> cells;
		if (!Core::Decode(a_item.words, options.capacity, options.layout, frameStats, cells))
			return;
		if (fingerprint.is_open()) {
			// 32 bytes a frame: the dHash, the serial, the snapshot, then the eye.
			const std::uint64_t record[3] = { Core::DHash(frameStats.grid), a_item.ids.serial, a_item.ids.snapshot };
			fingerprint.write(reinterpret_cast<const char*>(record), sizeof(record));
			const float eye[2] = { a_item.ids.eye[0], a_item.ids.eye[1] };
			fingerprint.write(reinterpret_cast<const char*>(eye), sizeof(eye));
		}
		const auto found = gates.Feed(a_item.ids, frameStats, cells);
		const std::uint64_t bytes = a_item.words.size() * 4ull;
		{
			std::scoped_lock guard(lock);
			++stats.readbacks;
			stats.bytes += bytes;
			stats.maxBytes = (std::max)(stats.maxBytes, bytes);
		}
		Emit(found);
	}

	void Output::Emit(const std::vector<Core::Event>& a_found)
	{
		{
			std::scoped_lock guard(lock);
			for (const auto& event : a_found)
				++stats.events[event.kind];
			stats.gates = gates.Count();
		}
		for (const auto& event : a_found) {
			events << Core::ToJson(event, options.name) << '\n';
			logger::info("[FlickerScope] {}: {} event at frame {} (present {}), hold {}, {} cells, rect {}x{} at {},{}, spike {:.3f} ({:.2f}x floor){}", options.name,
				event.kind, event.testSerial, event.frames.size() > 2 ? event.frames[2].ids.present : 0u, event.hold, event.cellCount, event.rectPx[2], event.rectPx[3],
				event.rectPx[0], event.rectPx[1], event.spike, event.ratioOverFloor, event.suspect ? ", reprojection suspect" : "");
		}
		if (!a_found.empty())
			events.flush();
	}

	void Output::Finish(const std::string& a_descJson)
	{
		{
			std::scoped_lock guard(lock);
			stopping = true;
		}
		wake.notify_all();
		if (thread.joinable())
			thread.join();
		// The worker is gone: the gates are this thread's now.
		Emit(gates.Flush());
		const auto s = Stats();
		std::string kinds;
		for (const auto& [kind, count] : s.events)
			kinds += std::format("{}\"{}\":{}", kinds.empty() ? "" : ",", kind, count);
		const auto& g = s.gates;
		std::ofstream summary(options.directory / "summary.json", std::ios::binary | std::ios::trunc);
		summary << std::format(
			"{{\"name\":\"{}\",\"seconds\":{:.1f},\"desc\":{},\"layout\":{{\"analysis\":[{},{}],\"cells\":[{},{}],\"display\":[{},{}],\"max_hold\":{}}},"
			"\"readbacks\":{},\"bytes\":{},\"max_bytes\":{},\"events\":{{{}}},"
			"\"gates\":{{\"frames\":{},\"tested\":{},\"cells\":{},\"components\":{},\"dropped_area\":{},\"dropped_periodic\":{},\"dropped_baseline\":{},\"events\":{},\"gaps\":{}}}}}\n",
			options.name, std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), a_descJson, options.layout.analysisWidth, options.layout.analysisHeight, options.layout.cellsX, options.layout.cellsY, options.layout.displayWidth,
			options.layout.displayHeight, options.layout.maxHold, s.readbacks, s.bytes, s.maxBytes, kinds, g.frames, g.tested, g.cells, g.components, g.droppedArea,
			g.droppedPeriodic, g.droppedBaseline, g.events, g.gaps);
		events.flush();
	}

	OutputStats Output::Stats() const
	{
		std::scoped_lock guard(lock);
		return stats;
	}
}

#endif
