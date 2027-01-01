#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::TreeWind::TreeWalk
{
	/**
	 * @brief Pushes a move event after the tree manager's animation walk ran a tree's UpdateSelectedDownwardPass (SE 26517 +0x10E, AE 27095 +0x315).
	 * That pass shrinks the tree's multibound bound by about 15% with no other event, and on AE its bones change there too.
	 */
	void Install();
	/** @brief Before any hook is written, since the thunk replaces the call inline. */
	void Preflight();
}
