#pragma once

#include <cstdint>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Lod::Covers
{
	/*
	 * A cover is the loaded content of one cell that stands in for the cell's object LOD: the cell's references with distant LOD, or its
	 * large references. The object LOD of a cell hides when the cover is drawn, and shows again before the cover detaches.
	 *
	 * The engine hides it by a clock instead: 1.2 s after the cell's last reference loaded, the fade-in time, and only when the terrain
	 * manager's round-robin next visits the LOD block, seconds later. It decides in BGSTerrainNode::UpdateObjectSegments, from
	 * TESObjectCELL::IsLODHideTimeReached and BGSLargeRefData::IsCellLoaded. Here both answer whether the cover is drawn, and the
	 * update runs as soon as one is. The references' fade-in ends with it, since the engine would fade them in over the LOD.
 * Until then the references are held at fade amount 0, so the ones that wait for their textures do not show beside the LOD.
	 *
	 * A cell's land is a cover too, for the terrain LOD: it is lowered under the loaded cells inside one rectangle, which here holds only
	 * cells whose land is drawn.
	 *
	 * The engine also drops LOD blocks that precomputed data calls hidden from the player's cell. From the air they are not, so they stay.
	 */

	/** @brief Main thread, at install: the engine hooks. */
	void Install();

	/** @brief Render thread. The installed publications draw a_token's cover, so its LOD can go from the next game update on. */
	void NoteDrawn(std::uint64_t a_token);

	/** @brief A report window's counts. */
	struct Totals
	{
		std::uint64_t opened = 0, drawn = 0, detached = 0, segmentUpdates = 0;
		double averageMs = 0.0, maxMs = 0.0;  // from the cover's attach to its LOD's segment update
	};
	Totals Take();
}
