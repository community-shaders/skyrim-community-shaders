#pragma once

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief Main::RenderDepth (SE 100421, AE 107139) driven by CS in the engine function's order, with no engine function called.
	 * Render owner, inside the depth pass hook.
	 */
	void RenderDepth(bool a_firstPerson, bool a_controlDriven);

	/**
	 * @brief Main::RenderShadowMasks (SE 100422, AE 107140) driven by CS, with no engine function called: the world's masks, when the
	 * scene's shadows are on. Render owner.
	 */
	void RenderShadowMasks();

	/**
	 * @brief Main::RenderFirstPersonView (SE 100411, AE 107129) driven by CS, with no engine function called: DCLF's first-person colour
	 * epoch, then the sun glare over it. The sun's second occlusion query is not made, since Main::RenderWorld's already tests against the
	 * first-person depth. Render owner.
	 */
	void RenderFirstPersonView();
}
