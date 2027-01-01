#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	/** @brief The startup step's pipeline builds. */
	struct PrecompileProgress
	{
		bool pending = false;  // the startup gate holds while set, unless shader compilation went to the background
		std::uint32_t total = 0;
		std::uint32_t finished = 0;  // built, failed or left for play
		// Stages are being read or compiled, and no pipeline has finished yet.
		bool preparing = false;
		std::uint32_t stages = 0;
		std::uint32_t stagesFinished = 0;
	};
}
