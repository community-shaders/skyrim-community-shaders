// string and printing related helpers

#pragma once
#include <string_view>

namespace Util
{
	std::string GetFormattedVersion(const REL::Version& version);

	/** @brief Dev build label: "[branch][describe]". */
	std::string GetBuildLabel();

	/**
	 * @brief Normalizes a file path by replacing backslashes with forward slashes,
	 *        removing redundant slashes, and converting all characters to lowercase.
	 *
	 * This function ensures that the file path uses consistent forward slashes
	 * (`/`), eliminates consecutive slashes (`//`), and converts all characters
	 * in the path to lowercase for case-insensitive comparisons.
	 *
	 * @param a_path The original file path to be normalized.
	 * @return A normalized file path as a lowercase string with single forward slashes.
	 */
	std::string FixFilePath(const std::string& a_path);
	/** @brief UTF-16 to UTF-8. */
	std::string WStringToString(const std::wstring& wideString);

	/**
	 * Formats a float value as milliseconds, using 2 or 3 decimal places as appropriate.
	 * Returns '0 ms' for exact zero values.
	 */
	std::string FormatMilliseconds(float ms);
	/**
	 * Formats a file size in bytes to a human-readable string (KB/MB).
	 * @param bytes The file size in bytes
	 * @return Formatted string like "1.2 MB" or "512 KB"
	 */
	std::string FormatFileSize(uint64_t bytes);
	/**
	 * Returns a human-readable string for the time elapsed since the given filesystem time point (e.g., '5s ago', '2m ago', '1h ago').
	 * @param fileTime The filesystem time point to calculate time ago from
	 * @return Formatted string showing time elapsed (e.g., "5s ago", "2m ago", "1h ago", or "Unknown" on error)
	 */
	std::string FormatTimeAgo(std::filesystem::file_time_type fileTime);

	/**
	 * Formats a duration given in milliseconds as HH:MM:SS.
	 * Suitable for displaying long-running operation times (e.g. shader compilation).
	 *
	 * @param ms Duration in milliseconds. Fractional milliseconds are truncated.
	 *           Non-finite (NaN/inf) or negative values are clamped to "00:00:00".
	 *           Durations >= 24 hours display hours without limit (e.g., "125:34:56").
	 * @return Formatted string like "00:02:35" or "00:00:00" for invalid inputs
	 */
	std::string FormatDuration(double ms);

	/**
	 * Formats a delta value with percentage difference for A/B test comparisons.
	 * Returns a string like "+0.45 ms (+12.3%)" or "-0.23 ms (-8.1%)".
	 *
	 * @param a The first value (typically Variant A)
	 * @param b The second value (typically Variant B)
	 * @param threshold Minimum percentage difference to display (default 0.01 = 1%)
	 * @return Formatted string showing delta and percentage difference
	 */
	std::string FormatDeltaWithPercent(float a, float b, float threshold = 0.01f);

	/** Case-insensitive equality for two strings. */
	bool IEquals(std::string_view a, std::string_view b);

	/** @brief ASCII-lowercased copy of the string. */
	std::string ToLower(std::string text);

	/** @brief One field of a CSV row: quoted, its quotes doubled, when it holds a quote, a comma or a line break. */
	std::string CsvField(std::string_view text);

	/** @brief The local time now for a file's name: "20261231-235959". */
	std::string FileStamp();

	/**
	 * @brief Reads the UTF-8 code point at `pos` and advances `pos` past it. A malformed byte reads as itself, one byte
	 * long, so the walk always makes progress.
	 */
	char32_t NextCodepoint(std::string_view text, size_t& pos);

	/** @brief Case-folded code point for search, for every script with case (Latin, Cyrillic, Greek...), not only ASCII. */
	char32_t FoldCodepoint(char32_t c);

	/** @brief Case-folded UTF-8 copy of the string, for matching user-typed searches in any language. */
	std::string FoldForSearch(std::string_view text);

	/** @brief Splits an identifier on camel case, '_' and '-' into capitalized words ("LocTypeCity" to "Loc Type City"). */
	std::string PrettifyIdentifier(std::string_view id);
}  // namespace Util
