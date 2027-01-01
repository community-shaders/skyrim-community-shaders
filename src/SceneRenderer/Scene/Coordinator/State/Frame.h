#pragma once

#include "SceneRenderer/Scene/Channels.h"

// The newest frame inputs taken, and the frame and pass count.

namespace SceneRenderer::Scene
{
	struct CoordinatorFrame
	{
		FrameInputs sceneInputs;
		std::uint32_t verdictsApplied = 0;  // InvalidateVerdicts
		// Lags the render thread's frame.
		std::uint32_t sceneFrame = 0;
		std::uint64_t passSerial = 0;
		std::uint64_t passWorld = 0;  // Holders::WorldStamp at the pass's start
		std::shared_ptr<const Extensions::AncestorValueMap> ancestorMap;
		std::uint64_t ancestorMapGeneration = ~0ull;
		Channels& channels = Channels::Get();
	};
}
