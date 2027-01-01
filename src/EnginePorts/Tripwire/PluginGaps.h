#pragma once

#include <string_view>

/**
 * @brief Calls of other plugins that were dropped, refused or answered with null. The rest of such a plugin's drawing still works, so each
 * line names the call. A call site is logged once.
 */
namespace RenderGraph::Engine::Tripwire::PluginGaps
{
	/**
	 * @brief Logs a call from a_caller, a return address, unless it is CS or the game. a_method and a_reason must be string literals: a
	 * repeated call is found by their addresses. a_detail tells calls of one site apart. Any thread.
	 */
	void Note(const void* a_caller, const char* a_interface, const char* a_method, const char* a_reason, std::string_view a_detail = {});
}
