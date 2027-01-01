#pragma once

// The late poses: scene graph parts a plugin hides after the shadow maps by shrinking nodes. They become rows for a second copy of the
// frame's placements and palettes, which the epochs from the depth commit on read. Only the game half reads the engine.
//
// The game half's end searches the roots for nodes far smaller than their parent. That confirms this frame's plan and becomes the next
// frame's. So a hide that starts shows one frame late, while one that stops does not, because the check takes it out of the plan.

#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace SceneRenderer::LatePoses
{
	/** @brief Plain data, with no engine reference. */
	struct FramePlan
	{
		/** @brief A hidden node's shrink in world space: x' = center + factor * (x - center). */
		struct Scale
		{
			float center[3]{};
			float factor = 1.0f;
		};
		/** @brief A skin with bones under a hidden node. Per bone, its scale's index + 1, or 0. */
		struct Skin
		{
			const void* geometry = nullptr;  // a key, never dereferenced
			std::uint32_t boneRows = 0;      // three per bone, as in the palette block
			std::vector<std::uint16_t> scaleOf;
		};
		/** @brief A geometry without a skin, whose placement row shrinks whole. */
		struct Rigid
		{
			const void* geometry = nullptr;
			std::uint16_t scale = 0;
		};
		std::vector<Scale> scales;
		std::vector<Skin> skins;
		std::vector<Rigid> rigid;
	};

	struct Location
	{
		std::uint32_t slot = kNoObjectSlot, layerSlot = kNoObjectSlot, boneOffset = 0, boneRows = 0;
		// The newest samples the drawn rows are blended from. Null when the drawn rows are the sample's.
		const float* sampledWorld = nullptr;
		const float* sampledLayerWorld = nullptr;
		const float* sampledPalette = nullptr;
	};

	/** @brief The late copies' rows that differ from the frame's. */
	struct Rows
	{
		std::vector<BindlessPlacement> placements;
		std::vector<std::uint32_t> placementSlots;  // one per placement row
		std::vector<FrameValues::PaletteRow> palettes;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> paletteRuns;  // first row and row count, in palette order
		void Clear()
		{
			placements.clear();
			placementSlots.clear();
			palettes.clear();
			paletteRuns.clear();
		}
	};

	/** @brief Game thread. The frame's plan from last frame's search, or null. */
	std::shared_ptr<const FramePlan> PrepareFrame();

	/**
	 * @brief Game thread, at the game half's end. Searches the roots for next frame, and returns this frame's plan: the same one while all its
	 * nodes are still hidden, one without those that are not, or null.
	 */
	std::shared_ptr<const FramePlan> ConfirmFrame();

	/** @brief The producer. Applies a_plan into a_out. a_find gives a geometry's rows. A skin whose palette is not the plan's size is left out. */
	void BuildRows(const FramePlan& a_plan, const std::function<bool(const void*, Location&)>& a_find, const std::vector<BindlessPlacement>& a_rows,
		const std::vector<FrameValues::PaletteRow>& a_palettes, Rows& a_out);
}
