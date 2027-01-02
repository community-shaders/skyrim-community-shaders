#pragma once

// Client-side bridge to the devbench host (https://github.com/alandtse/devbench).
// Registers Community Shaders' tools into devbench over its cross-plugin C-ABI so they are
// drivable from the shared bench (MCP + REST).
//
// The implementation compiles only with -DDEVBENCH_BRIDGE_ENABLED (set by CMake when the
// `devbench-api` port is available); otherwise this file compiles to an empty Install().
// When built in, Install() still does nothing if no devbench host is there, so players without devbench pay nothing.

#include <filesystem>
#include <optional>
#include <string>

namespace DevBenchBridge
{
	/** @brief A tool devbench can call. */
	struct Tool
	{
		const char* name;           /**< @brief "communityshaders.<tool>". */
		json (*build)(const json&); /**< @brief The answer to a call's arguments, on devbench's listener thread. May throw. */
		const char* descriptor;     /**< @brief Its description and input schema, as JSON text. */
	};

	/** @brief Registers a_tool, which must live as long as the game. Does nothing without devbench. Only in builds with the bridge. */
	void Register(const Tool& a_tool);

	// Fetch the devbench interface (after kPostLoad) and register our tools. No-op if
	// devbench is not present or the bridge was built disabled. Safe to call always.
	void Install();

	/** @brief Runs the tools' jobs for the render thread. Render thread, the frame's end. */
	void RunRenderJobs();

	/** @brief One tool call devbench routed to Community Shaders. */
	struct Request
	{
		std::string tool;                     /**< @brief Registered tool name, e.g. communityshaders.feature. */
		std::filesystem::file_time_type time; /**< @brief When it arrived (file clock, for Util::FormatTimeAgo). */
	};

	/** @brief The most recent tool call; nothing before the first one or when the bridge is not built. Thread-safe. */
	std::optional<Request> GetLastRequest();
}
