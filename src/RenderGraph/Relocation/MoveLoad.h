#pragma once

namespace RenderGraph::Relocation
{
	/**
	 * @brief CS_ORG_MOVE_LOAD=<n>, a load for measuring what moves cost: n moves of 256 KB textures at each relocation commit, made on a
	 * worker as the mover makes its own. Nothing reads the textures. Once a frame, render owner, before the seal. Nothing without the switch.
	 */
	void MoveLoadFrame();

	/** @brief Stops the worker and lets go of the textures. Render owner, before the host goes. */
	void StopMoveLoad();
}
