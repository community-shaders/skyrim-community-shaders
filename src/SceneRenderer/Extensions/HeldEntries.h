#pragma once

// Objects that a coordinator component holds out of the drawn set.

#include "SceneRenderer/Extensions/CoordinatorComponents.h"

#include <ankerl/unordered_dense.h>

#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	/**
	 * @brief A component's held out objects, by slot. It keeps the component's commit hooks live while it holds one, so the component
	 * uses them for nothing else. An entry that already has a veto is its owner's until that lets go: Settle then puts the hold back.
	 * Scene lane only.
	 */
	class HeldEntries
	{
	public:
		using Context = Api::CoordinatorComponentContext;

		/** @brief Holds a_geometry, the object of a_slot, instead of the one held there before. */
		void Hold(const Context& a_context, std::uint32_t a_slot, const void* a_geometry);
		/** @brief Draws the object of a_slot again, if it is held. */
		void Release(const Context& a_context, std::uint32_t a_slot);
		void Clear(const Context& a_context);
		/** @brief For the component's commit.settle hook. */
		void Settle(const Context& a_context) const;

		std::size_t Count() const { return bySlot.size(); }

	private:
		ankerl::unordered_dense::map<std::uint32_t, const void*> bySlot;
	};
}
