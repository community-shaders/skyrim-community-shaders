#pragma once

/** @brief Whether the GPU device was lost. BasicRHI reports a loss once per device, from the thread that saw it. */
namespace RenderGraph::Engine::Native::DeviceLoss
{
	/** @brief Sets BasicRHI's loss callback. Before any device is made. */
	void Install();

	/** @brief Any thread. */
	void Note();

	/** @brief Any thread. */
	bool Seen();
}
