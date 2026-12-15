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
	/** @brief What a fatal error's message box tells the player, in plain words and translated. */
	struct FatalHelp
	{
		std::string what;    // what happened; empty for a general sentence
		std::string advice;  // what to try; empty for the general advice, or for none when `what` is set
	};

	/** @brief The general advice: start again, then choose another graphics API, with the lines that do it. */
	std::string GeneralFatalAdvice();

	/**
	 * @brief The one fatal call of the render graph and its ports. Graph mode has no D3D11 fallback, so a failure stops the game here.
	 *
	 * Logs "[ORG] fatal: <area>: <why>" as critical (tests match "fatal: <area>"), flushes the log, shows a message box and ends the
	 * process. The box says what happened and what to try, then where the log is, and "<area>: <why>" last, as the technical details.
	 * Release keeps a soft path only for tap errors (Frame::Driver::MismatchFatal).
	 * Any thread.
	 * @param a_area What failed, as the logs name it, such as "Volumetric Shadows" or "frame revision".
	 * @param a_why What went wrong, for the log and the details.
	 * @param a_help What the player reads, where the cause is one they can act on.
	 */
	[[noreturn]] void Fatal(std::string_view a_area, std::string_view a_why, const FatalHelp& a_help = {});

	/**
	 * @brief While it lives, every Fatal on its thread gives a_hint as its advice: what the player can do about it, for code that
	 * installs something the player chose. One at a time.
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
