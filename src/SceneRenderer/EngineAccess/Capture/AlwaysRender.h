#pragma once

// The portal graphs' always-render lists (BSPortalGraph +0x58), kept from SceneWriterFramework's SWF_EVENT_ALWAYS_RENDER.
//
// A reference whose 3D touches two or more portals when it is placed is taken out of its room and drawn with no parent from its graph's
// always-render list. The detach from the room is an in-world one, so its records leave the world there. The list's writers report each
// object that enters or leaves the list, on their thread. An entry seeds its records as an in-world attach does. An exit takes it out of
// the world, unless an attach has put it under a room again.

namespace SceneRenderer::AlwaysRender
{
	/** @brief Subscribes to SWF_EVENT_ALWAYS_RENDER at install. SWF_CAP_ALWAYS_RENDER is one of SceneWriter::kRequiredCaps. */
	void Install();

	/** @brief Any thread. a_object is a key, never read. */
	bool Listed(const void* a_object);

	/** @brief The main thread, once an update: what the writers reported goes into the table that Listed looks in first. */
	void Update();
}
