#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>

namespace RenderGraph::Frame
{
	/** @brief The parity of every frame that runs on a_slot: a slot is the frame number modulo the slot count, which is even. */
	constexpr std::uint32_t ParityOfSlot(std::uint32_t a_slot)
	{
		return a_slot & 1u;
	}

	/** @brief One frame's description of a stage per parity, made when a slot of it first asks. Rows that pick a history follow the parity. */
	template <class Fields, class Describe>
	class SlotDescriptions
	{
	public:
		explicit SlotDescriptions(Describe a_describe) :
			describe(std::move(a_describe)) {}

		void Set(std::uint32_t a_slot, const Fields& a_fields) { made[ParityOfSlot(a_slot)] = a_fields; }

		const Fields& Of(std::uint32_t a_slot)
		{
			auto& fields = made[ParityOfSlot(a_slot)];
			if (!fields)
				fields = describe(ParityOfSlot(a_slot));
			return *fields;
		}

	private:
		Describe describe;
		std::array<std::optional<Fields>, 2> made;
	};
}
