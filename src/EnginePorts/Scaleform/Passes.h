#pragma once

#include <cstdint>
#include <string>

namespace RenderGraph::Engine::Scaleform
{
	struct Display;
}

/** @brief The render graph side of Scaleform: the Interface anchor's client, its surfaces, pipelines and commits. Render thread. */
namespace RenderGraph::Engine::Scaleform::Passes
{
	void Setup();

	bool Ready();

	/** @brief The size of the scratch images GFx's pushed render targets are drawn into. A larger target can't be drawn. */
	bool ScratchSize(std::uint32_t& a_width, std::uint32_t& a_height);

	std::uint32_t ScratchCount();

	/** @brief Any thread. The most Interface instances each surface's displays reached since the start. */
	std::string DescribeInstances();

	/**
	 * @brief Draws a_display on the graph. False with a_reason when it did not, and a_lagged when that is only schedule lag. True with an
	 * a_reason means that some of its draws were left out or read zero, and a_lagged then that some wait for a texture still loading.
	 */
	bool Submit(Display& a_display, const char*& a_reason, bool& a_lagged);
}
