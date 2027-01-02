#include "I18n.h"

#include <Windows.h>
#include <regex>

#include "Utils/FileSystem.h"

namespace
{
	/** Validates a locale code against a strict pattern to prevent path traversal. */
	bool IsValidLocaleCode(const std::string& locale)
	{
		// Allow: 2-3 letter language, optional underscore + 2-4 letter region
		// Examples: "en", "zh_CN", "pt_BR", "ja", "kok_IN"
		static const std::regex pattern(R"(^[a-zA-Z]{2,3}(_[a-zA-Z]{2,4})?$)");
		return std::regex_match(locale, pattern);
	}

	/**
	 * The arguments a printf-style string reads, in order, one token per argument: the length modifier that
	 * changes what is read, then i (integer), f (floating point), s (narrow string), p (pointer) or n.
	 * Conversions that read the same argument share a token: d/i/o/u/x/X/c all read an int, h and hh read an
	 * int-promoted value, and %f equals %lf. Anything else stays distinct, so %ls, %hs, %lld or %I64d never
	 * match %s or %d. MSVC's %S and %C read wide characters and map to the l forms.
	 * With @p spaceFlag, a space after % is a flag as printf reads it ("% d" reads an int). It is off for text
	 * that is not a printf format, where "100% de" is prose.
	 */
	std::vector<std::string> PrintfArguments(std::string_view text, bool spaceFlag)
	{
		const std::string_view flags = spaceFlag ? "-+#0 " : "-+#0";
		constexpr std::string_view lengths = "hljztLIw";
		constexpr std::string_view digits = "0123456789";
		std::vector<std::string> arguments;
		for (size_t i = 0; i + 1 < text.size(); ++i) {
			if (text[i] != '%')
				continue;
			size_t j = i + 1;
			if (text[j] == '%') {
				i = j;
				continue;
			}
			std::vector<std::string> pending;
			while (j < text.size() && flags.find(text[j]) != std::string_view::npos)
				++j;
			if (j < text.size() && text[j] == '*') {
				pending.emplace_back("i");
				++j;
			}
			while (j < text.size() && digits.find(text[j]) != std::string_view::npos)
				++j;
			if (j < text.size() && text[j] == '.') {
				++j;
				if (j < text.size() && text[j] == '*') {
					pending.emplace_back("i");
					++j;
				}
				while (j < text.size() && digits.find(text[j]) != std::string_view::npos)
					++j;
			}
			const size_t lengthStart = j;
			while (j < text.size() && lengths.find(text[j]) != std::string_view::npos) {
				const bool sized = text[j] == 'I';
				++j;
				while (sized && j < text.size() && digits.find(text[j]) != std::string_view::npos)
					++j;
			}
			if (j >= text.size())
				break;
			std::string length(text.substr(lengthStart, j - lengthStart));
			std::string token;
			switch (text[j]) {
			case 'd':
			case 'i':
			case 'o':
			case 'u':
			case 'x':
			case 'X':
			case 'c':
				if (length == "h" || length == "hh")
					length.clear();
				token = length + 'i';
				break;
			case 'C':
				token = "li";
				break;
			case 'e':
			case 'E':
			case 'f':
			case 'F':
			case 'g':
			case 'G':
			case 'a':
			case 'A':
				if (length == "l")
					length.clear();
				token = length + 'f';
				break;
			case 's':
				token = length + 's';
				break;
			case 'S':
				token = "ls";
				break;
			case 'p':
				token = "p";
				break;
			case 'n':
				token = "n";
				break;
			default:
				break;
			}
			if (!token.empty()) {
				arguments.insert(arguments.end(), pending.begin(), pending.end());
				arguments.push_back(std::move(token));
				i = j;
			}
		}
		return arguments;
	}

	/** Whether a translation reads only arguments the English text passes, in the same order and types. */
	bool ReadsSubsetOf(const std::vector<std::string>& translation, const std::vector<std::string>& english)
	{
		return translation.size() <= english.size() && std::equal(translation.begin(), translation.end(), english.begin());
	}

	/**
	 * Whether a translation reads only printf arguments its English source passes. English that reads
	 * arguments is a printf format, so its translation is parsed with the space flag as printf would;
	 * otherwise "% d" in a translation is treated as prose, as it is in most text with a percent sign.
	 */
	bool IsSafeTranslation(std::string_view translation, std::string_view english)
	{
		const bool isFormat = !PrintfArguments(english, false).empty();
		return ReadsSubsetOf(PrintfArguments(translation, isFormat), PrintfArguments(english, isFormat));
	}

	/** Drops translations that would read printf arguments the English text does not pass, so they fall back to English. */
	void DropUnsafeFormats(std::unordered_map<std::string, std::string>& strings, const std::unordered_map<std::string, std::string>& english, const std::string& locale)
	{
		size_t dropped = 0;
		for (auto it = strings.begin(); it != strings.end();) {
			const auto source = english.find(it->first);
			if (source != english.end() && !IsSafeTranslation(it->second, source->second)) {
				if (dropped++ < 8)
					logger::warn("[I18n] '{}' in locale '{}' has format specifiers that differ from English, using English", it->first, locale);
				it = strings.erase(it);
			} else {
				++it;
			}
		}
		if (dropped)
			logger::warn("[I18n] Locale '{}': {} translation(s) replaced by English for unsafe format specifiers", locale, dropped);
	}
}

void I18n::InitEarly()
{
	Init();
	const auto settings = Util::FileHelpers::ReadJsonObject(Util::PathHelpers::GetSettingsUserPath(), "user config (language)");
	if (!settings)
		return;
	const auto general = settings->find("General");
	if (general == settings->end() || !general->is_object())
		return;
	const auto language = general->find("Language");
	SetLocale(language != general->end() && language->is_string() ? language->get<std::string>() : DetectSystemLocale());
}

void I18n::Init()
{
	std::unique_lock lock(mutex_);

	// Always load English as the fallback
	if (!LoadLocaleInto("en", fallback_)) {
		logger::info(
			"[I18n] en.json not found or empty. "
			"Inline defaults from T(key, default) will be used.");
	}

	DiscoverLocales();

	// Determine which locale to use.
	// The saved locale preference is read from SettingsUser.json by InitEarly() and State::Load(),
	// and forwarded here via SetLocale() before or after Init().
	// If currentLocale_ was already set (via an early SetLocale call), honour it.
	if (currentLocale_ != "en") {
		std::unordered_map<std::string, std::string> loaded;
		if (LoadLocaleInto(currentLocale_, loaded)) {
			strings_ = std::move(loaded);
		} else {
			logger::warn("[I18n] Could not load locale '{}', falling back to English.",
				currentLocale_);
			strings_.clear();
			currentLocale_ = "en";
		}
	}

	logger::info("[I18n] Initialized. Locale: {}  |  {} available locale(s)  |  {} fallback keys",
		currentLocale_, availableLocales_.size(), fallback_.size());
}

const char* I18n::Get(std::string_view key, const char* defaultText) const
{
	std::string keyStr(key);

	// Fast path: try under shared lock (concurrent readers OK)
	{
		std::shared_lock lock(mutex_);

		// 1. Try current locale -- an empty value means untranslated (Weblate stores it
		// this way rather than omitting the key), so fall through to English instead.
		if (!strings_.empty()) {
			auto it = strings_.find(keyStr);
			if (it != strings_.end() && !it->second.empty()) {
				// A missing English key skips the format check at load time.
				if (!defaultText || it->second.find('%') == std::string::npos ||
					fallback_.contains(keyStr) || IsSafeTranslation(it->second, defaultText))
					return it->second.c_str();
			}
		}

		// 2. Try English fallback (from en.json)
		{
			auto it = fallback_.find(keyStr);
			if (it != fallback_.end()) {
				return it->second.c_str();
			}
		}

		if (defaultText)
			keyStr = defaultText;
		if (auto it = defaultCache_.find(keyStr); it != defaultCache_.end())
			return it->c_str();
	}

	std::unique_lock lock(mutex_);
	return defaultCache_.insert(std::move(keyStr)).first->c_str();
}

std::string I18n::Format(std::string_view key,
	const std::unordered_map<std::string, std::string>& args,
	const char* defaultText) const
{
	const char* raw = Get(key, defaultText);
	return SubstitutePlaceholders(std::string(raw), args);
}

std::string I18n::GetCurrentLocale() const
{
	std::shared_lock lock(mutex_);
	return currentLocale_;
}

void I18n::SetLocale(const std::string& locale)
{
	std::unique_lock lock(mutex_);

	if (locale == currentLocale_)
		return;

	if (!IsValidLocaleCode(locale)) {
		logger::warn("[I18n] Rejected invalid locale code: '{}'", locale);
		return;
	}

	if (locale == "en") {
		// English uses fallback_ directly; no need for strings_
		strings_.clear();
		defaultCache_.clear();
		currentLocale_ = "en";
		generation_.fetch_add(1, std::memory_order_relaxed);
		logger::info("[I18n] Switched to English (en).");
		return;
	}

	std::unordered_map<std::string, std::string> loaded;
	if (LoadLocaleInto(locale, loaded)) {
		strings_ = std::move(loaded);
		defaultCache_.clear();
		currentLocale_ = locale;
		generation_.fetch_add(1, std::memory_order_relaxed);
		logger::info("[I18n] Switched to locale '{}'.", locale);
	} else {
		logger::warn("[I18n] Failed to load locale '{}'. Staying on '{}'.",
			locale, currentLocale_);
	}
}

int I18n::GetCoveragePercent() const
{
	std::shared_lock lock(mutex_);
	if (currentLocale_ == "en" || fallback_.empty())
		return 100;
	size_t translated = 0;
	for (const auto& [key, value] : strings_) {
		if (!value.empty() && fallback_.contains(key))
			++translated;
	}
	return static_cast<int>(translated * 100 / fallback_.size());
}

std::vector<std::pair<std::string, std::string>> I18n::GetAvailableLocales() const
{
	std::shared_lock lock(mutex_);
	return availableLocales_;
}

void I18n::Reload()
{
	std::unique_lock lock(mutex_);

	fallback_.clear();
	strings_.clear();
	defaultCache_.clear();
	availableLocales_.clear();

	LoadLocaleInto("en", fallback_);
	DiscoverLocales();

	if (currentLocale_ != "en") {
		std::unordered_map<std::string, std::string> loaded;
		if (LoadLocaleInto(currentLocale_, loaded)) {
			strings_ = std::move(loaded);
		} else {
			logger::warn(
				"[I18n] Reload: could not load locale '{}', "
				"falling back to English.",
				currentLocale_);
			currentLocale_ = "en";
		}
	}

	generation_.fetch_add(1, std::memory_order_relaxed);
	logger::info("[I18n] Reloaded. Locale: {}  |  {} fallback keys",
		currentLocale_, fallback_.size());
}

// ─── Private ─────────────────────────────────────────────────────────────────

void I18n::DiscoverLocales()
{
	auto translationsPath = Util::PathHelpers::GetTranslationsPath();

	if (!std::filesystem::exists(translationsPath)) {
		logger::info("[I18n] Translations directory not found: {}",
			translationsPath.string());
		// At minimum, register English as available
		availableLocales_.emplace_back("en", "English");
		return;
	}

	for (const auto& entry : std::filesystem::directory_iterator(translationsPath)) {
		if (!entry.is_regular_file())
			continue;
		auto ext = entry.path().extension().string();
		// Case-insensitive extension check
		std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
		if (ext != ".json")
			continue;

		auto locale = entry.path().stem().string();
		if (!IsValidLocaleCode(locale))
			continue;
		std::string displayName = locale;  // default to code

		// Try to read _meta.language for a friendly display name
		if (const auto document = Util::FileHelpers::ReadJsonObject(entry.path(), "locale file")) {
			if (locale != "en" && std::ranges::none_of(document->items(), [this](const auto& item) {
					const auto& value = item.value();
					if (item.key() == "_meta" || !value.is_string())
						return false;
					const auto& text = value.template get_ref<const std::string&>();
					const auto source = fallback_.find(item.key());
					return !text.empty() && (source == fallback_.end() || IsSafeTranslation(text, source->second));
				}))
				continue;
			if (const auto meta = document->find("_meta"); meta != document->end() && meta->is_object()) {
				if (const auto language = meta->find("language"); language != meta->end() && language->is_string())
					displayName = language->get<std::string>();
			}
		} else if (locale != "en") {
			continue;
		}

		availableLocales_.emplace_back(locale, displayName);
	}

	// Sort with "en" (English) first, then alphabetically by display name
	std::sort(availableLocales_.begin(), availableLocales_.end(),
		[](const auto& a, const auto& b) {
			if (a.first == b.first)
				return false;
			if (a.first == "en")
				return true;
			if (b.first == "en")
				return false;
			if (a.second != b.second)
				return a.second < b.second;
			return a.first < b.first;
		});

	if (availableLocales_.empty() || availableLocales_.front().first != "en")
		availableLocales_.insert(availableLocales_.begin(), { "en", "English" });
}

bool I18n::LoadLocaleInto(const std::string& locale,
	std::unordered_map<std::string, std::string>& target) const
{
	auto filePath = GetLocaleFilePath(locale);

	std::string error;
	const auto document = Util::FileHelpers::ReadJsonObject(filePath, "locale file", 0, &error);
	if (!document) {
		if (error.empty())
			logger::info("[I18n] Locale file not found: {}", filePath.string());
		return false;
	}

	for (const auto& [key, value] : document->items()) {
		if (key == "_meta")
			continue;

		if (value.is_string() && (locale == "en" || !value.get_ref<const std::string&>().empty())) {
			target[key] = value.get<std::string>();
		}
	}

	if (locale != "en")
		DropUnsafeFormats(target, fallback_, locale);
	logger::info("[I18n] Loaded {} keys from '{}'", target.size(), filePath.string());
	return !target.empty();
}

std::filesystem::path I18n::GetLocaleFilePath(const std::string& locale) const
{
	return Util::PathHelpers::GetTranslationsPath() / (locale + ".json");
}

std::string I18n::SubstitutePlaceholders(const std::string& tmpl,
	const std::unordered_map<std::string, std::string>& args)
{
	if (args.empty())
		return tmpl;

	std::string result;
	result.reserve(tmpl.size());

	size_t i = 0;
	while (i < tmpl.size()) {
		if (tmpl[i] == '{') {
			auto closePos = tmpl.find('}', i + 1);
			if (closePos != std::string::npos) {
				auto name = tmpl.substr(i + 1, closePos - i - 1);
				auto it = args.find(name);
				if (it != args.end()) {
					result += it->second;
					i = closePos + 1;
					continue;
				}
			}
		}
		result += tmpl[i];
		++i;
	}

	return result;
}

std::string I18n::DetectSystemLocale() const
{
	// Get the Windows UI language (LANGID = primary + sublanguage)
	LANGID langId = GetUserDefaultUILanguage();
	WORD primary = PRIMARYLANGID(langId);
	WORD sub = SUBLANGID(langId);

	// Map Windows LANG_* constants to our locale codes
	std::string detected;
	switch (primary) {
	case LANG_CHINESE:
		// Distinguish Simplified vs Traditional
		if (sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE) {
			detected = "zh_CN";
		} else {
			detected = "zh_TW";
		}
		break;
	case LANG_JAPANESE:
		detected = "ja";
		break;
	case LANG_KOREAN:
		detected = "ko";
		break;
	case LANG_DUTCH:
		detected = "nl";
		break;
	case LANG_SWEDISH:
		detected = "sv";
		break;
	case LANG_GERMAN:
		detected = "de";
		break;
	case LANG_FRENCH:
		detected = "fr";
		break;
	case LANG_SPANISH:
		detected = "es";
		break;
	case LANG_PORTUGUESE:
		if (sub == SUBLANG_PORTUGUESE_BRAZILIAN) {
			detected = "pt_BR";
		} else {
			detected = "pt";
		}
		break;
	case LANG_RUSSIAN:
		detected = "ru";
		break;
	case LANG_ITALIAN:
		detected = "it";
		break;
	case LANG_POLISH:
		detected = "pl";
		break;
	case LANG_TURKISH:
		detected = "tr";
		break;
	case LANG_THAI:
		detected = "th";
		break;
	case LANG_VIETNAMESE:
		detected = "vi";
		break;
	case LANG_UKRAINIAN:
		detected = "uk";
		break;
	default:
		detected = "en";
		break;
	}

	// Check if the detected locale has a translation file available
	std::shared_lock lock(mutex_);
	for (const auto& [code, name] : availableLocales_) {
		if (code == detected) {
			return detected;
		}
	}

	// Try matching just the primary language prefix (e.g. "zh" matches "zh_CN")
	std::string prefix = detected.substr(0, 2);
	for (const auto& [code, name] : availableLocales_) {
		if (code == prefix || code.starts_with(prefix + "_")) {
			return code;
		}
	}

	return "en";
}
