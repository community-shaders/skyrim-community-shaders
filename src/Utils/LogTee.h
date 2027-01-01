#pragma once

// The plugin log's fan-out sink: other sinks can be added for a while, as the diagnostic capture does to copy the lines it logs. The log
// file itself sits behind a guard against floods (GuardSink).

#include <memory>

namespace spdlog::sinks
{
	class sink;
}

namespace Util::LogTee
{
	/** @brief SKSEPlugin_Load, after SKSE::Init, which replaces the default logger. */
	void Install();

	/** @brief Any thread: a_sink receives every line logged from now on, until RemoveSink. Does nothing before Install. */
	void AddSink(const std::shared_ptr<spdlog::sinks::sink>& a_sink);
	void RemoveSink(const std::shared_ptr<spdlog::sinks::sink>& a_sink);

	/** @brief The log's line pattern, for a sink added here to match the log file's. */
	inline constexpr const char* kPattern = "[%T.%e] [%=5t] [%L] %v";
}
