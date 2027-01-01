#pragma once

#include <cstdint>

namespace SceneRenderer::Scene
{
	/** @brief What a texture slot of a material record does with its new binding. */
	enum class SlotStep : std::uint8_t
	{
		Take,   // the new binding
		Keep,   // the previous one
		Empty,  // the null texture, until the new one is answered
	};

	/**
	 * @brief Set members draw a resolved material, and nothing else draws them. So it stays drawable: until every new view is answered it
	 * keeps its previous textures, and a slot that had none reads the null texture. A material that was never resolved has no members yet.
	 */
	constexpr SlotStep HeldSlotStep(bool a_materialResolved, bool a_anyPending, bool a_slotBound)
	{
		if (!a_materialResolved || !a_anyPending)
			return SlotStep::Take;
		return a_slotBound ? SlotStep::Keep : SlotStep::Empty;
	}
}
