#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace org
{
	class GraphHost;
	class LatchBlock;
}

namespace RenderGraph
{
	/**
	 * @brief The one fatal call of the render graph and its ports. Graph mode has no D3D11 fallback, so a failure stops the game here.
	 *
	 * Logs "[ORG] fatal: <area>: <why>" as critical (tests match "fatal: <area>"), flushes the log, and fails through stl::report_and_fail, which shows
	 * "Community Shaders: <area>: <why>". Release keeps a soft path only for tap errors (Frame::Driver::MismatchFatal).
	 * Any thread.
	 * @param a_area What failed, as the logs name it, such as "Volumetric Shadows" or "frame revision".
	 * @param a_why What went wrong.
	 */
	[[noreturn]] void Fatal(std::string_view a_area, std::string_view a_why);

	/**
	 * @brief While it lives, every Fatal on its thread ends with a_hint: what the player can do about it, for code that installs
	 * something the player chose. One at a time.
	 */
	class FatalHint
	{
	public:
		explicit FatalHint(std::string a_hint);
		~FatalHint();
		FatalHint(const FatalHint&) = delete;
		FatalHint& operator=(const FatalHint&) = delete;
	};

	/**
	 * @brief An error handler for a library that reports errors through a callback (org::RunReadback::ErrorHandler).
	 * It calls Fatal, naming a_area, with the library's message.
	 */
	std::function<void(std::string_view)> FatalHandler(std::string_view a_area);

	/** @brief The render graph's host, at a port's setup. Fatal, naming a_area, when the graph does not run. */
	org::GraphHost& RequireGraphHost(std::string_view a_area);

	/**
	 * @brief A latch block named a_name with a_bytes a run (org::LatchBlock::Create). Fatal when it cannot be made: graph mode has no
	 * path without it.
	 */
	std::shared_ptr<org::LatchBlock> MakeLatch(std::string a_name, std::uint32_t a_bytes);
}
