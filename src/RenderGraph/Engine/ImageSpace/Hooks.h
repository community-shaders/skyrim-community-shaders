#pragma once

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief Main::RenderWorld sets this to 0 for RenderSSAO's first call and 1 for the composite. The copy of kMAIN into kSNOW_SWAP runs between them. */
	bool& SsaoComposite();

	/** @brief Setup, once: hooks the Render of the full-screen blur and get-hit effects (vtable slot 1). */
	void InstallSlotHooks();
}
