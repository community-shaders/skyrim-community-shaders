// Which description a stage's frame slots take when a row follows the frame's parity (SlotDescriptions).
#include "Check.h"
#include "RenderGraph/Frame/SlotParity.h"

#include <array>
#include <cstdint>

namespace
{
	constexpr std::uint32_t kSlots = 4;

	/** @brief A stage with one row for each parity, and a setting both share. */
	struct Fields
	{
		std::uint32_t setting = 0;
		std::uint32_t row = 0;
		bool operator==(const Fields&) const = default;
	};
}

int main()
{
	using namespace RenderGraph::Frame;

	for (std::uint64_t frame = 1; frame < 64; ++frame)
		Require(ParityOfSlot(static_cast<std::uint32_t>(frame % kSlots)) == (frame & 1u), "a slot has the parity of its frames");

	{
		std::array<int, 2> calls{};
		const auto describe = [&](std::uint32_t a_parity) {
			++calls[a_parity];
			return Fields{ 7, 1u << a_parity };
		};
		SlotDescriptions<Fields, decltype(describe)> described(describe);
		described.Set(1, { 7, 2 });
		Require(described.Of(1).row == 2 && described.Of(3).row == 2 && calls[0] == 0 && calls[1] == 0, "a description given is not made again");
		Require(described.Of(0).row == 1 && described.Of(2).row == 1 && calls[0] == 1, "the other parity is described once, when asked for");
	}
}
