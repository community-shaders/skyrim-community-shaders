#include "Format.h"
#include "Globals.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace Util
{
	std::string GetFormattedVersion(const REL::Version& version)
	{
		const auto& v = version.string(".");
		return v.substr(0, v.find_last_of("."));
	}

	std::string GetBuildLabel()
	{
		if (Plugin::BUILD_BRANCH.empty())
			return std::format("[{}]", Plugin::BUILD_DESCRIBE);
		return std::format("[{}][{}]", Plugin::BUILD_BRANCH, Plugin::BUILD_DESCRIBE);
	}

	std::string FixFilePath(const std::string& a_path)
	{
		std::string lowerFilePath = a_path;

		// Replace all backslashes with forward slashes
		std::replace(lowerFilePath.begin(), lowerFilePath.end(), '\\', '/');

		// Remove consecutive forward slashes
		std::string::iterator newEnd = std::unique(lowerFilePath.begin(), lowerFilePath.end(),
			[](char a, char b) { return a == '/' && b == '/'; });
		lowerFilePath.erase(newEnd, lowerFilePath.end());

		// Convert all characters to lowercase
		std::transform(lowerFilePath.begin(), lowerFilePath.end(), lowerFilePath.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });

		return lowerFilePath;
	}

	std::string WStringToString(const std::wstring& wideString)
	{
		std::string result;
		std::transform(wideString.begin(), wideString.end(), std::back_inserter(result), [](wchar_t c) {
			return (char)c;
		});
		return result;
	}

	std::string FormatMilliseconds(float ms)
	{
		if (std::abs(ms) < 1e-4f)
			return "0 ms";
		std::ostringstream oss;
		if (ms < 0.1f)
			oss << std::fixed << std::setprecision(3) << ms << " ms";
		else
			oss << std::fixed << std::setprecision(2) << ms << " ms";
		return oss.str();
	}

	std::string FormatFileSize(uint64_t bytes)
	{
		if (bytes >= 1024 * 1024) {
			char buffer[32];
			sprintf_s(buffer, "%.1f MB", static_cast<float>(bytes) / (1024 * 1024));
			return buffer;
		} else {
			char buffer[32];
			sprintf_s(buffer, "%.1f KB", static_cast<float>(bytes) / 1024);
			return buffer;
		}
	}

	std::string FormatTimeAgo(std::filesystem::file_time_type fileTime)
	{
		try {
			// Convert filesystem time to system time correctly
			// std::filesystem::file_time_type uses Windows FILETIME epoch (1601-01-01)
			// std::chrono::system_clock uses Unix epoch (1970-01-01)
			// Difference is 11644473600 seconds (number of seconds between 1601-01-01 and 1970-01-01)
			constexpr int64_t WINDOWS_TO_UNIX_EPOCH_SECONDS = 11644473600LL;
			auto fileDuration = fileTime.time_since_epoch();
			auto systemDuration = std::chrono::duration_cast<std::chrono::system_clock::duration>(
				fileDuration - std::chrono::seconds(WINDOWS_TO_UNIX_EPOCH_SECONDS));
			auto systemTime = std::chrono::system_clock::time_point(systemDuration);
			auto fileTimeT = std::chrono::system_clock::to_time_t(systemTime);
			auto nowT = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());

			// Check if file time is in the future
			if (fileTimeT > nowT) {
				return "Future";
			}

			// Calculate duration in seconds
			auto seconds = static_cast<int64_t>(nowT - fileTimeT);

			// Format based on time difference
			if (seconds < 60) {
				return std::to_string(seconds) + "s ago";
			} else if (seconds < 3600) {
				return std::to_string(seconds / 60) + "m ago";
			} else if (seconds < 86400) {
				return std::to_string(seconds / 3600) + "h ago";
			} else {
				return std::to_string(seconds / 86400) + "d ago";
			}
		} catch (const std::exception&) {
			return "Unknown";
		}
	}

	std::string FormatDuration(double ms)
	{
		// Validate input: handle negative, NaN, and infinite values
		if (!std::isfinite(ms) || ms < 0.0) {
			return "00:00:00";
		}

		// Use int64_t to avoid overflow on long durations (>596 hours with int)
		int64_t total_s = static_cast<int64_t>(ms) / 1000;
		int64_t hours = total_s / 3600;
		int64_t minutes = (total_s % 3600) / 60;
		int64_t seconds = total_s % 60;
		return fmt::format("{:02}:{:02}:{:02}", hours, minutes, seconds);
	}

	std::string FormatDeltaWithPercent(float a, float b, float threshold)
	{
		float delta = b - a;
		const float percentDelta = a > 0.0f ? 100.0f * delta / a : 0.0f;
		char buffer[64];
		if (std::abs(percentDelta) >= threshold) {
			sprintf_s(buffer, " (%+.1f%%)", percentDelta);
		} else {
			buffer[0] = '\0';
		}
		return (delta > 0.0f ? "+" : "") + FormatMilliseconds(delta) + buffer;
	}

	bool IEquals(std::string_view a, std::string_view b)
	{
		return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
										   [](char ca, char cb) {
											   return std::tolower(static_cast<unsigned char>(ca)) == std::tolower(static_cast<unsigned char>(cb));
										   });
	}

	std::string ToLower(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return text;
	}

	std::string CsvField(std::string_view text)
	{
		if (text.find_first_of("\",\r\n") == std::string_view::npos)
			return std::string(text);
		std::string field = "\"";
		for (const char c : text) {
			if (c == '"')
				field += '"';
			field += c;
		}
		return field + '"';
	}

	std::string FileStamp()
	{
		const auto now = std::time(nullptr);
		std::tm local{};
		localtime_s(&local, &now);
		char text[32]{};
		std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
		return text;
	}

	char32_t NextCodepoint(std::string_view text, size_t& pos)
	{
		const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
		const unsigned char lead = byte(pos);
		const size_t length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 :
		                                    (lead >> 4) == 0xE     ? 3 :
		                                    (lead >> 3) == 0x1E    ? 4 :
		                                                             0;
		if (length <= 1 || pos + length > text.size()) {
			++pos;
			return lead;
		}
		char32_t c = lead & (0x7F >> length);
		for (size_t i = 1; i < length; ++i) {
			if ((byte(pos + i) & 0xC0) != 0x80) {
				++pos;
				return lead;
			}
			c = (c << 6) | (byte(pos + i) & 0x3F);
		}
		pos += length;
		return c;
	}

	char32_t FoldCodepoint(char32_t c)
	{
		if (c < 0x80)
			return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
		if (c > 0xFFFF)
			return c;
		// CharLowerW given a value below 0x10000 lowercases that one character, independent of the C locale
		return static_cast<char32_t>(reinterpret_cast<std::uintptr_t>(CharLowerW(reinterpret_cast<LPWSTR>(static_cast<std::uintptr_t>(c)))));
	}

	std::string FoldForSearch(std::string_view text)
	{
		std::string folded;
		folded.reserve(text.size());
		for (size_t pos = 0; pos < text.size();) {
			const char32_t c = FoldCodepoint(NextCodepoint(text, pos));
			if (c < 0x80) {
				folded += static_cast<char>(c);
			} else if (c < 0x800) {
				folded += static_cast<char>(0xC0 | (c >> 6));
				folded += static_cast<char>(0x80 | (c & 0x3F));
			} else if (c < 0x10000) {
				folded += static_cast<char>(0xE0 | (c >> 12));
				folded += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
				folded += static_cast<char>(0x80 | (c & 0x3F));
			} else {
				folded += static_cast<char>(0xF0 | (c >> 18));
				folded += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
				folded += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
				folded += static_cast<char>(0x80 | (c & 0x3F));
			}
		}
		return folded;
	}

	std::string PrettifyIdentifier(std::string_view id)
	{
		if (id.empty())
			return {};

		std::string result;
		result.reserve(id.size() + id.size() / 4);
		const auto appendSpaceIfNeeded = [&]() {
			if (!result.empty() && result.back() != ' ')
				result += ' ';
		};

		for (size_t i = 0; i < id.size(); ++i) {
			const char character = id[i];
			if (character == '_' || character == '-') {
				appendSpaceIfNeeded();
				continue;
			}

			if (i > 0 && std::isupper(static_cast<unsigned char>(character))) {
				const char previous = id[i - 1];
				const bool previousUpper = std::isupper(static_cast<unsigned char>(previous));
				const bool previousSeparator = previous == '_' || previous == '-';
				if ((!previousUpper && !previousSeparator) ||
					(previousUpper && i + 1 < id.size() && std::islower(static_cast<unsigned char>(id[i + 1]))))
					appendSpaceIfNeeded();
			}

			const bool startsWord = result.empty() || result.back() == ' ';
			result += startsWord ? static_cast<char>(std::toupper(static_cast<unsigned char>(character))) : character;
		}

		return result;
	}
}  // namespace Util
