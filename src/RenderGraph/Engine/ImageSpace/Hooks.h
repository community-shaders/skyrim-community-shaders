#pragma once

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief Logs each hook another plugin has on an ImageSpace effect, with its DLL. CS's version runs instead: it doesn't enter the
	* engine's effects, and where an engine call still leads to CS's hook (a menu's copy, the compute SAO) CS's hook is put back over the
	* other one. Once, at the first world frame's post chain, when every plugin has installed its hooks. Render owner.
	*/
	void CheckOtherPluginsHooksOnce();
}
