#pragma once

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DCLF::Features::FirstPerson
{
	struct FirstPersonFrame
	{
		bool latch = false;
		std::uint32_t latchFrame = ~0u;
		// World space, for the frame of depthFrame. previous is the camera of the render previousRender (FrameView::RenderSerial), for the motion vectors.
		std::array<std::byte, Draws::kViewBlockBytes> perFrame{};
		std::array<float, 16> viewProj{};
		RE::NiPoint3 eye;
		Draws::PreviousCamera previous;
		std::uint64_t previousRender = ~0ull;
		// Whose depth epoch built the sequences the colour epoch draws.
		std::uint32_t depthFrame = ~0u;
		// Why this frame has no depth epoch although the view has members, else null.
		const char* depthMissed = nullptr;
		// Since the last report. missed counts the frames whose colour could draw but did not.
		std::uint64_t frames = 0, depthEpochs = 0, colourEpochs = 0, missed = 0;
		const char* missedCause = "";
	};

	/** @brief Render thread. The report reads and resets its counters. */
	inline FirstPersonFrame& FrameState()
	{
		static FirstPersonFrame frame;
		return frame;
	}
}
