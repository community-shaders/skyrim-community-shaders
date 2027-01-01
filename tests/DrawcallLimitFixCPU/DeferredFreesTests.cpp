// Blocks dropped while background readers may hold them: none is freed under a reader, and none is left once the readers are done.
#include "Check.h"
#include "EngineFixes/DeferredFrees.h"

#include <array>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace
{
	constexpr std::uint32_t kAlive = 0xA11FE;
	constexpr std::uint32_t kFreed = 0xDEAD;

	// A "free" only marks the block, so a reader that comes too late reads the mark and not memory of somebody else.
	struct Block
	{
		std::atomic<std::uint32_t> state{ kAlive };
	};

	struct Entry
	{
		Entry* next = nullptr;
		std::uint64_t freeAt = 0;
		Block* block = nullptr;
	};

	struct Runs : org::async::NoPinStops
	{};
	using Frees = EngineFixes::DeferredFrees<Entry, Runs>;
	using Epochs = Frees::Epochs;

	std::unique_ptr<Entry> Of(Block& a_block, std::uint64_t a_freeAt) { return std::make_unique<Entry>(Entry{ nullptr, a_freeAt, &a_block }); }
	void Free(Entry& a_entry) { a_entry.block->state.store(kFreed, std::memory_order_relaxed); }

	void WaitsForTheRun()
	{
		Frees frees;
		std::array<Block, 2> blocks;
		{
			const Epochs::Pin first;
			frees.Push(Of(blocks[0], Epochs::Advance()));
			frees.Drain(Free);
			Check(blocks[0].state == kAlive, "the block stays while the run goes on");
		}
		{
			const Epochs::Pin next;
			frees.Push(Of(blocks[1], Epochs::Advance()));
			frees.Drain(Free);
			Check(blocks[0].state == kFreed, "a later run does not keep an earlier drop");
			Check(blocks[1].state == kAlive, "the second waits for the run that covers it");
		}
		frees.Drain(Free);
		Check(blocks[1].state == kFreed, "and goes after it");
	}

	void Threads()
	{
		constexpr int kReaders = 2, kDroppers = 2, kDrops = 20000;
		Frees frees;
		// Every block there will be, so a late read stays inside memory the test owns.
		std::vector<Block> blocks(kDroppers * (kDrops + 1));
		std::array<std::atomic<Block*>, kDroppers> linked{};
		for (int dropper = 0; dropper < kDroppers; ++dropper)
			linked[dropper] = &blocks[dropper * (kDrops + 1)];

		std::atomic<bool> stop = false;
		std::atomic<int> freed = 0, lateReads = 0;
		std::vector<std::thread> readers, droppers;
		for (int i = 0; i < kReaders; ++i)
			readers.emplace_back([&] {
				while (!stop.load(std::memory_order_relaxed)) {
					const Epochs::Pin pin;
					for (auto& link : linked) {
						const auto* block = link.load(std::memory_order_acquire);
						for (int read = 0; read < 16; ++read)
							if (block->state.load(std::memory_order_relaxed) != kAlive)
								++lateReads;
					}
				}
			});
		const auto free = [&](Entry& a_entry) {
			Free(a_entry);
			++freed;
		};
		for (int dropper = 0; dropper < kDroppers; ++dropper)
			droppers.emplace_back([&, dropper] {
				for (int drop = 0; drop < kDrops; ++drop) {
					auto* old = &blocks[dropper * (kDrops + 1) + drop];
					linked[dropper].store(old + 1, std::memory_order_release);  // unlinks the old one
					frees.Drain(free);
					frees.Push(Of(*old, Epochs::Advance()));
				}
			});
		for (auto& thread : droppers)
			thread.join();
		stop = true;
		for (auto& thread : readers)
			thread.join();
		frees.Drain(free);
		Check(lateReads == 0, "no reader sees a freed block");
		Check(freed == kDroppers * kDrops, "every dropped block is freed once");
	}
}

int main()
{
	WaitsForTheRun();
	Threads();
	return failures ? 1 : 0;
}
