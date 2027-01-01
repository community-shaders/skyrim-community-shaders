// Input/Seqlock.h with one writer and two readers: no reader sees a torn value, or an older one after a newer one.
#include "Input/Seqlock.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace
{
	/** Every word holds the same number, so a torn copy shows. */
	struct Value
	{
		std::array<std::uint64_t, 6> words{};
		std::uint32_t last = 0;
	};

	Value Make(std::uint32_t a_number)
	{
		Value value;
		value.words.fill(a_number);
		value.last = a_number;
		return value;
	}
}

int main()
{
	constexpr std::uint32_t kWrites = 500'000;
	Input::Seqlock<Value> lock;
	std::atomic<bool> failed{ false };
	const auto read = [&] {
		for (std::uint32_t seen = 0; seen < kWrites && !failed.load();) {
			const Value value = lock.Load();
			for (const auto word : value.words)
				if (word != value.last)
					failed.store(true);
			if (value.last < seen)
				failed.store(true);
			seen = value.last;
		}
	};
	std::thread first(read), second(read);
	for (std::uint32_t i = 1; i <= kWrites; ++i)
		lock.Store(Make(i));
	first.join();
	second.join();
	if (failed.load()) {
		std::fprintf(stderr, "SeqlockTests: a reader saw a torn or an older value\n");
		return EXIT_FAILURE;
	}
}
