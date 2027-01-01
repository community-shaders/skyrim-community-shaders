#pragma once

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief Puts CS's detours back where another plugin hooked the same function over them and an engine call has to reach CS's. Game thread, at the
	* first update with a loaded world, when every plugin has installed its hooks and before the world is drawn.
	*/
	void RestoreHooksOnce();
}
