// AdoptedSettingCell (Utils/AdoptedSettingCell.h): a reader beside the writer gets each value whole, and never an older one than before.
#include "Check.h"
#include "Utils/AdoptedSettingCell.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <thread>

namespace
{
	// Every word of a value holds the same number, so a value made of two stores shows.
	template <std::size_t Words>
	void WriterBesideReader()
	{
		using Value = std::array<std::uint32_t, Words>;
		constexpr std::uint32_t kStores = 2'000'000;
		CS::AdoptedSettingCell cell;
		Value value{};
		cell.Store(value.data(), sizeof(value));
		std::atomic<bool> reading{ false };
		std::thread reader([&] {
			std::uint32_t last = 0;
			while (last != kStores) {
				Value read{};
				cell.Load(read.data(), sizeof(read));
				reading.store(true, std::memory_order_relaxed);
				for (const auto word : read)
					Require(word == read[0], "a value of two stores");
				Require(read[0] >= last, "an older value after a newer one");
				last = read[0];
			}
		});
		while (!reading.load(std::memory_order_relaxed))
			std::this_thread::yield();
		for (std::uint32_t i = 1; i <= kStores; ++i) {
			value.fill(i);
			cell.Store(value.data(), sizeof(value));
		}
		reader.join();
	}

	// A size that is no multiple of 8 comes back whole and writes nothing behind the value.
	void OddSizes()
	{
		for (std::size_t size = 1; size <= CS::kAdoptedSettingCapacity; ++size) {
			std::array<unsigned char, CS::kAdoptedSettingCapacity + 1> in{}, out{};
			for (std::size_t i = 0; i < size; ++i)
				in[i] = static_cast<unsigned char>(i + 1);
			out.fill(0xCC);
			CS::AdoptedSettingCell cell;
			cell.Store(in.data(), size);
			cell.Load(out.data(), size);
			for (std::size_t i = 0; i < out.size(); ++i)
				Require(out[i] == (i < size ? in[i] : 0xCC), "the bytes of an odd size");
		}
	}
}

int main()
{
	OddSizes();
	WriterBesideReader<1>();
	WriterBesideReader<2>();
	WriterBesideReader<3>();
	WriterBesideReader<8>();
}
