#pragma once

#include "RenderGraph/Fatal.h"

namespace SceneRenderer::Extensions
{
	/** @brief Stops the game over a registration that is incomplete or clashes with another. */
	template <class... Args>
	[[noreturn]] void Refuse(fmt::format_string<Args...> a_format, Args&&... a_args)
	{
		::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format(a_format, std::forward<Args>(a_args)...));
	}
}
