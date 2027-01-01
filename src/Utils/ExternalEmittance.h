#pragma once

#include <RE/B/BSRenderPass.h>

namespace ExternalEmittance
{
	/** @brief Records the authored Own Emit flag before placement binds an external color. */
	void RecordOwnEmit(const RE::BSShaderProperty& a_property, RE::BSGeometry* a_geometry);

	/** @brief Returns whether a tri shape combines external emittance with authored Own Emit. */
	bool UsesOwnEmit(const RE::BSShaderProperty& a_property, RE::BSGeometry& a_geometry);

	/**
	 * @brief Check whether the external emittance flag should be suppressed for a render pass.
	 *
	 * Returns true when the pass is in an interior cell, the shader has the external emittance
	 * flag set, but the geometry has no emittance source attached.
	 *
	 * @param a_pass The render pass to evaluate.
	 * @return True if external emittance should be suppressed.
	 */
	bool ShouldSuppress(const RE::BSRenderPass* a_pass);

	/**
	 * @brief Update the extra shader descriptor bitmask for external emittance suppression.
	 *
	 * Sets or clears the SuppressExternalEmittance bit in the global permutation data
	 * based on the result of ShouldSuppress for the given pass.
	 *
	 * @param a_pass The render pass to evaluate.
	 */
	void UpdatePermutation(const RE::BSRenderPass* a_pass);
}
