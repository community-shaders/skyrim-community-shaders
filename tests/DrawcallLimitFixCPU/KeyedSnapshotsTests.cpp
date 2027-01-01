// KeyedSnapshots (Features/Particles/KeyedSnapshots.h): what the engine's updates write from any thread, and one producer reads.
#include <atomic>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Particles/KeyedSnapshots.h"

namespace
{
	struct Copy
	{
		std::vector<std::uint32_t> values;
	};
	struct Written
	{
		std::uint32_t copies = 0;
	};
	using Snapshots = DCLF::Features::KeyedSnapshots<Copy, Written>;

	auto Of(std::uint32_t a_value)
	{
		return [a_value](Copy& a_copy, Written& a_state) -> std::optional<std::uint32_t> {
			++a_state.copies;
			a_copy.values.assign(8, a_value);
			return a_value;
		};
	}

	void OneThread()
	{
		Snapshots snapshots;
		int first = 0, second = 0;
		Check(!snapshots.Write(&first, Of(1)), "a key was followed before any run");
		Check(!snapshots.Follow(nullptr), "no key got a record");
		auto* record = snapshots.Follow(&first);
		snapshots.EndRun();
		Check(snapshots.Followed() == 1, "one key is followed");
		Check(!snapshots.Take(*record), "there was a copy before the first write");
		Check(!snapshots.Write(&second, Of(1)), "a key nobody follows was written");

		Check(snapshots.Write(&first, Of(5)), "a followed key was not written");
		const auto* copy = snapshots.Take(*record);
		Check(copy && copy->values[0] == 5 && record->taken == 1, "the first copy did not arrive");
		Check(snapshots.Write(&first, [](Copy&, Written&) -> std::optional<std::uint32_t> { return std::nullopt; }), "a write without a change is no miss");
		Check(snapshots.Take(*record) == copy && record->taken == 1, "a write without a change replaced the copy");

		// A copy that does not fit waits, and the one before stays.
		snapshots.Write(&first, Of(9));
		const auto fits = [](std::uint32_t a_note) { return a_note <= 5; };
		Check(snapshots.Take(*record, fits)->values[0] == 5, "a copy that does not fit was taken");
		Check(snapshots.Take(*record)->values[0] == 9 && record->taken == 2, "the copy that waited was lost");

		// An update that arrives while another is copied is copied after it.
		bool again = false;
		std::uint32_t value = 20;
		snapshots.Write(&first, [&](Copy& a_copy, Written&) -> std::optional<std::uint32_t> {
			a_copy.values.assign(8, value);
			if (!std::exchange(again, true)) {
				value = 21;
				snapshots.Write(&first, Of(0));
			}
			return 0u;
		});
		Check(snapshots.Take(*record)->values[0] == 21, "an update during another's copy was lost");

		// A key that is listed again in time keeps its record. One that is not goes, once no writer can have it.
		for (int run = 0; run < 8; ++run)
			snapshots.EndRun();
		Check(snapshots.Follow(&first) == record, "a key was dropped too soon");
		snapshots.EndRun();
		snapshots.Write(&first, [&](Copy&, Written&) -> std::optional<std::uint32_t> {
			for (int run = 0; run < 9; ++run)
				snapshots.EndRun();
			Check(snapshots.Followed() == 0 && snapshots.Waiting() == 1, "a record went while a writer had it");
			return std::nullopt;
		});
		snapshots.EndRun();
		Check(snapshots.Waiting() == 0, "a dropped record stayed");
		Check(!snapshots.Write(&first, Of(1)), "a dropped key was written");
	}

	// Writers of the same keys on several threads, while the producer drops keys and follows them again.
	void ManyThreads()
	{
		constexpr std::size_t kKeys = 16;
		constexpr int kRuns = 20000;
		Snapshots snapshots;
		int keys[kKeys]{};
		std::atomic<std::uint32_t> newest[kKeys]{};
		std::atomic<bool> stop{ false };
		const auto write = [&](std::size_t a_key) {
			newest[a_key].fetch_add(1);
			snapshots.Write(&keys[a_key], [&](Copy& a_copy, Written&) -> std::optional<std::uint32_t> {
				a_copy.values.assign(8, newest[a_key].load());
				return 0u;
			});
		};
		std::vector<std::thread> writers;
		for (std::size_t w = 0; w < 3; ++w)
			writers.emplace_back([&, w] {
				for (std::size_t i = w; !stop.load(std::memory_order_relaxed); ++i)
					write(i % kKeys);
			});
		std::vector<std::uint32_t> last(kKeys);
		for (int run = 0; run < kRuns; ++run) {
			for (std::size_t k = 0; k < kKeys; ++k) {
				// Half the keys pause long enough to be dropped.
				if (k % 2 && (run / 16) % 2)
					continue;
				if (const auto* copy = snapshots.Take(*snapshots.Follow(&keys[k]))) {
					bool whole = copy->values.size() == 8;
					for (const auto value : copy->values)
						whole = whole && value == copy->values[0];
					Require(whole, "a copy was read while it was written");
					Require(copy->values[0] >= last[k], "an older copy came after a newer one");
					last[k] = copy->values[0];
				}
			}
			snapshots.EndRun();
		}
		stop.store(true);
		for (auto& writer : writers)
			writer.join();
		// Whatever raced, the last update's state is what stays.
		std::vector<Snapshots::Record*> records;
		for (auto& key : keys)
			records.push_back(snapshots.Follow(&key));
		snapshots.EndRun();
		std::vector<std::thread> ends;
		for (int w = 0; w < 3; ++w)
			ends.emplace_back([&] {
				for (std::size_t k = 0; k < kKeys; ++k)
					write(k);
			});
		for (auto& end : ends)
			end.join();
		for (std::size_t k = 0; k < kKeys; ++k)
			Require(snapshots.Take(*records[k])->values[0] == newest[k].load(), "the last update was lost");
		snapshots.EndRun();
		Require(snapshots.Waiting() == 0, "something stayed with no writer left");
	}
}

int main()
{
	OneThread();
	ManyThreads();
	if (!failures)
		std::printf("KeyedSnapshotsTests passed\n");
	return failures ? 1 : 0;
}
