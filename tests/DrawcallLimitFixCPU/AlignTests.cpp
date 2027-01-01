// Util::AlignUp (Utils/Align.h), up to the largest value of a type.
#include "Check.h"
#include "Utils/Align.h"

#include <limits>

template <class T>
void AgainstSmallType()
{
	// Every pair of an 8-bit type, against the sum in a wider one.
	constexpr unsigned kMax = std::numeric_limits<T>::max();
	for (unsigned alignment = 1; alignment <= kMax; ++alignment)
		for (unsigned value = 0; value <= kMax; ++value)
			if (const unsigned expected = (value + alignment - 1) / alignment * alignment; expected <= kMax)
				Require(Util::AlignUp<T>(static_cast<T>(value), static_cast<T>(alignment)) == expected, "a value below the type's limit");
}

int main()
{
	AgainstSmallType<std::uint8_t>();
	constexpr auto kMost = std::numeric_limits<std::uint64_t>::max();
	Check(Util::AlignUp<std::uint64_t>(kMost, 3) == kMost, "the largest value, a multiple of 3 already");
	Check(Util::AlignUp<std::uint64_t>(kMost - 300, 256) == kMost - 255, "the last multiple of 256");
	return failures ? 1 : 0;
}
