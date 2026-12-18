#pragma once

// The portal graphs' always-render lists (BSPortalGraph +0x58), kept from SceneWriterFramework's SWF_EVENT_ALWAYS_RENDER.
//
// A reference whose 3D touches two or more portals when it is placed is taken out of its room and drawn with no parent from its
// graph's always-render list (skyrim-engine-notes.md, "Portal shared nodes"). The engine's detach of it from the room is an
// in-world detach, so its records leave the world there. The list's writers report each object that enters or leaves it, on the
// writer's thread. At an entry its records are seeded as an in-world attach seeds them, and it counts as in the world. At an exit
// it leaves the world, unless an attach has put it under a room again.

namespace SceneRenderer::AlwaysRender
{
	/** @brief Subscribes to SWF_EVENT_ALWAYS_RENDER at install. SWF_CAP_ALWAYS_RENDER is one of SceneWriter::kRequiredCaps. */
	void Install();

	/** @brief Any thread: whether a_object is in a portal graph's always-render list, as the list's writers reported it. A key, never read. */
	bool Listed(const void* a_object);

	/** @brief The main thread, once an update: what the writers reported goes into the table that Listed looks in first. */
	void Update();
}
