#pragma once

#include "RenderGraph/FrameAnchors.h"

/**
* @brief "Save LUT and Output Image": writes Color Grading's output and its baked LUT to DDS files. The chain's other images share memory
* within a frame, so after a request the chain is built with a pass that copies the output into a texture of its own. Nothing waits: the
* files are written in the background once the GPU has copied both. Render thread, except Request.
*/
namespace ColorGradingSave
{
	inline constexpr const char* kFolder = "SKSE\\Plugins\\CommunityShaders\\PostProcessing\\ColorGrading";

	/** @brief Any thread. It holds until the chain next draws the grading. */
	void Request();

	/** @brief Whether the chain needs the pass that copies the output. */
	bool Requested();

	/** @brief After a frame drew both images, which are RGBA16F. a_lut is empty when the grading used none. Answers a request. */
	void Drawn(const FrameAnchors::Texture& a_output, const FrameAnchors::Texture& a_lut);

	/** @brief Once a frame, after its GPU work was submitted. */
	void Service();
}
