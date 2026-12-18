#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <cstdint>
#include <functional>

namespace RenderGraph::Engine
{
	/** @brief In native mode with CS's post chain these are CS's fixed images. Otherwise they are the engine's targets of the call. */
	struct TonemapTargets
	{
		FrameAnchors::Texture input;
		FrameAnchors::Texture output;
		rhi::Format inputFormat{};     // rhi::Format::Unknown when not known
		rhi::Format outputFormat{};
		bool chain = false;  // the input is also written by a client that changes the scene
	};

	/**
	* @brief CS's work at the HDR effect's call site in RenderEndOfFrameEffects, in order: the Tonemap anchor, Effects11 (which may
	* replace the effect), then Post Processing's PreProcess. a_render draws the HDR effect from the source it is given into
	* a_output. Hooks.cpp's call-site hook and the native end-of-frame effects both run it. Render thread.
	*/
	void TonemapCallSite(std::uint32_t a_input, std::uint32_t a_output, const std::function<void(std::uint32_t)>& a_render);
}
