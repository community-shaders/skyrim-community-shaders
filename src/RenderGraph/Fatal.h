#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

namespace org
{
	class GraphHost;
}

namespace RenderGraph
{
	/** @brief What the message box tells the player, in plain words and translated. */
	struct FatalHelp
	{
		std::string what;    // empty for a general sentence
		std::string advice;  // empty for the general advice, or for none when `what` is set
	};

	/** @brief Start again, then choose another graphics API, with the lines that do it. */
	std::string GeneralFatalAdvice();

	/**
	 * @brief The one fatal call of the render graph and its ports: there is no other renderer to fall back to. Logs "[ORG] fatal: <area>:
	 * <why>", flushes the log, shows a message box and ends the process. Any thread.
	 * @param a_help What the player reads, where the cause is one they can act on.
	 */
	[[noreturn]] void Fatal(std::string_view a_area, std::string_view a_why, const FatalHelp& a_help = {});

	/** @brief While it lives, every Fatal on its thread gives a_hint as its advice, for code that installs something the player chose. One at
	*  a time. */
	class FatalHint
	{
	public:
		explicit FatalHint(std::string a_hint);
		~FatalHint();
		FatalHint(const FatalHint&) = delete;
		FatalHint& operator=(const FatalHint&) = delete;
	};

	/** @brief An error handler for a library that reports errors through a callback. It calls Fatal. */
	std::function<void(std::string_view)> FatalHandler(std::string_view a_area);

	/** @brief A log handler's body, for a library whose callback gives a level from its own enum. */
	template <class Level>
	void LogAt(Level a_level, std::string_view a_line, std::source_location a_where = std::source_location::current())
	{
		constexpr spdlog::level::level_enum levels[]{ spdlog::level::info, spdlog::level::warn, spdlog::level::err, spdlog::level::critical };
		static_assert(std::to_underlying(Level::Info) == 0 && std::to_underlying(Level::Warning) == 1 && std::to_underlying(Level::Error) == 2);
		spdlog::log(spdlog::source_loc{ a_where.file_name(), static_cast<int>(a_where.line()), a_where.function_name() }, levels[std::to_underlying(a_level)], "{}", a_line);
	}

	/** @brief The render graph's host. Fatal when the graph does not run. */
	org::GraphHost& RequireGraphHost(std::string_view a_area);
}
