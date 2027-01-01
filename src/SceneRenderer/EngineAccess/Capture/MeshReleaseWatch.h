#pragma once

// Compares the meshes and skin partitions of geometries that may have been swapped outside the engine's writers.
//
// XPMF stores a new TriShape straight into a geometry in the world (rendererData) and then releases the old one through the engine's
// buffer manager. No engine writer runs and it reports nothing. The release is the event:
// - a detour names each TriShape that a plugin's own code releases, in the order of the scene's other writes;
// - the scene lane finds the geometries whose records still name that mesh (MeshHolders) and hands them over (NoteHolder);
// - the main thread compares each one's live mesh with the record's at its next frame start, and captures it again when they differ.
// The skins that may get a morphed partition (SkinPartitionWatch) are compared by the same check.
// Many releases belong to no swap, or to one that was reported already. Then the meshes are equal and nothing is captured.

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer::MeshReleaseWatch
{
	/** @brief Main thread, PostPostLoad. */
	void Install();

	/**
	 * @brief Any thread that holds a_geometry: its record names a_mesh or a_partition, and the live one may differ. Null for one that isn't
	 * compared. Held until the main thread's next CheckHolders.
	 */
	void NoteHolder(RE::NiPointer<RE::BSGeometry> a_geometry, const void* a_mesh, const void* a_partition);

	/** @brief Main thread, at the frame values' input point, where no plugin's store runs beside the reads. On any other thread it does nothing and the holders wait. */
	void CheckHolders();
}
