#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace DCLF::Features::TreeWind::TreeAnimation
{
	/**
	 * @brief Keeps DCLF's trees off the tree manager's animation list, since they get their wind on the GPU. BSTreeManager's (AE 400330) list is at +0x50, under its lock at +0x18.
	 *
	 * The tree list loop (AE 27094) visits a tree only when its multibound's cull result is 1, and no engine cull sets it. So around the loop each
	 * owned tree's result is set from DCLF's verdict, then put back. Main thread, under the tree list's lock (+0x10).
	 */
	void Install();
	/** @brief Main thread. */
	std::size_t OwnedCount();
	/** @brief Main thread. Owns the fade roots the installed tables list. No tree is written before the first. */
	void AtUpdateEntry();
	/** @brief Main thread, at the world's end. Every owned tree goes back onto the list. */
	void EndWorld();
	void BeforeListLoop(std::byte* a_manager);
	void AfterListLoop();

	/** @brief Since the last Take. */
	struct Counters
	{
		bool installed = false;
		std::uint32_t listed = 0, held = 0;  // on the list now, owned trees off it
		float updateMs = 0.0f;               // the manager's own measure of its last update
		std::size_t ownedTrees = 0;
		std::uint64_t engineAdds = 0, engineRemoves = 0, clears = 0;
		std::uint64_t syncs = 0, takenOff = 0, putBack = 0, takenOffAgain = 0;
		std::uint64_t treeLoops = 0, treesIn = 0, treesOut = 0, noMultiBound = 0;
		std::array<std::uint64_t, 3> replaced{};
	};
	Counters Take();
}
