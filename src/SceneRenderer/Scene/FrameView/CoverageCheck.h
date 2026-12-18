#pragma once

// The scene coverage check under CS_DCLF_COVERAGE_STRICT: the world scene node walked live, so that each visible geometry that no
// category node, category root or family claim takes is named as dropped. A test and diagnostic check only: in normal running DCLF
// reads the scene from the hooks' events, never by walking it.

namespace SceneRenderer::Scene
{
	struct CategoryCapture;

	/**
	 * @brief Render thread, at each category capture. Does nothing unless CS_DCLF_COVERAGE_STRICT is on, and walks only at every
	 * 120th call. A geometry is noted (NoteDropped) when two walks in a row with a_capture's generation find it uncovered, so an
	 * object between a cell's attach and its capture is not named.
	 */
	void CheckSceneCoverage(const CategoryCapture& a_capture);
}
