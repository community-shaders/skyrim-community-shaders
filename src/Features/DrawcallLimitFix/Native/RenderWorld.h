#pragma once

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief Main::RenderWorld (SE 100424, AE 107142) driven by CS in the engine function's order, with no engine function called.
	 * It leaves out the light flare setup (the snapshot's screen blood block has it), the screen splatter's cull and submit, and the
	 * full-screen blur's camera test (the post chain keeps it). Render owner.
	 */
	void RenderWorld();
}
