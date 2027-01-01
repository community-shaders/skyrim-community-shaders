#pragma once

#include <ankerl/unordered_dense.h>

namespace SceneRenderer
{
	/**
	 * @brief The roots of the scene entries that get a kAccumulated verdict from the geometry DCLF draws under them: every tracked geometry
	 * under one is a table object or never draws into a shadow map. Immutable once published, any thread. Keys only: a root lives while the
	 * retirement node of a publication that names it is held.
	 */
	struct EntryRoots
	{
		ankerl::unordered_dense::set<const void*> roots;

		bool Contains(const void* a_root) const { return roots.contains(a_root); }
	};
}
