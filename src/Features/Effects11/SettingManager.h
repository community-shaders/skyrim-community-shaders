#pragma once

#include <array>
#include <optional>
#include <shared_mutex>
#include <string_view>

#include "Utils/Hash.h"

/**
 * @brief A setting's key or category, as a hash of its text. The compiler hashes a literal, so the per-frame lookups hash no text and
 * compare none. A text known only at run time must be a std::string.
 */
struct SettingName
{
	uint64_t hash;

	template <size_t N>
	consteval SettingName(const char (&a_literal)[N]) :
		hash(Util::Fnv1a{}.Bytes(std::string_view(a_literal, N - 1)).Value())
	{}
	SettingName(const std::string& a_text) :
		hash(Util::Fnv1a{}.Bytes(std::string_view(a_text)).Value())
	{}
};

enum class SettingType
{
	Bool,
	Float,
	TimeOfDay,
	ColorTimeOfDay
};

// Shared time-of-day index lookup used by both TimeOfDayValue and ColorTimeOfDayValue
inline std::optional<int> TimeOfDayIndexFromName(const std::string& name)
{
	static const std::pair<const char*, int> lookup[] = {
		{ "Dawn", 0 }, { "Sunrise", 1 }, { "Day", 2 }, { "Sunset", 3 },
		{ "Dusk", 4 }, { "Night", 5 }, { "InteriorDay", 6 }, { "InteriorNight", 7 }
	};
	for (const auto& [n, idx] : lookup) {
		if (name == n)
			return idx;
	}
	logger::warn("[SettingManager] Unknown time-of-day name '{}', no default used", name);
	return std::nullopt;
}

struct TimeOfDayValue
{
	float values[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };

	enum Index
	{
		Dawn = 0,
		Sunrise = 1,
		Day = 2,
		Sunset = 3,
		Dusk = 4,
		Night = 5,
		InteriorDay = 6,
		InteriorNight = 7,
		Total = 8
	};

	float& operator[](Index idx) { return values[idx]; }
	const float& operator[](Index idx) const { return values[idx]; }

	bool operator==(const TimeOfDayValue& other) const
	{
		return std::equal(std::begin(values), std::end(values), std::begin(other.values));
	}
};

struct ColorTimeOfDayValue
{
	float3 values[8] = {
		{ 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f },
		{ 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }
	};

	enum Index
	{
		Dawn = 0,
		Sunrise = 1,
		Day = 2,
		Sunset = 3,
		Dusk = 4,
		Night = 5,
		InteriorDay = 6,
		InteriorNight = 7,
		Total = 8
	};

	float3& operator[](Index idx) { return values[idx]; }
	const float3& operator[](Index idx) const { return values[idx]; }

	bool operator==(const ColorTimeOfDayValue& other) const
	{
		for (int i = 0; i < 8; ++i) {
			if (values[i].x != other.values[i].x || values[i].y != other.values[i].y || values[i].z != other.values[i].z) {
				return false;
			}
		}
		return true;
	}
};

/** @brief ini suffix of each time-of-day period, indexed like TimeOfDayValue. */
inline constexpr const char* kTimeOfDayNames[TimeOfDayValue::Total] = { "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night", "InteriorDay", "InteriorNight" };

static_assert(TimeOfDayValue::Total <= 8 && ColorTimeOfDayValue::Total <= 8, "periods must fit the uint8_t mask");
/** @brief Defined-period mask covering every time-of-day period; scalar settings always use it. */
inline constexpr uint8_t AllPeriodsMask = static_cast<uint8_t>((1u << TimeOfDayValue::Total) - 1);

using SettingValue = std::variant<bool, float, TimeOfDayValue, ColorTimeOfDayValue>;

struct Setting
{
	uint32_t id = 0;
	std::string key;
	std::string category;
	SettingType type;
	bool hasWeatherSupport;
	SettingValue defaultValue;
	SettingValue currentValue;
	SettingValue lastSavedValue;
	float minValue = 0.0f;
	float maxValue = 10.0f;
	float step = 0.01f;
	std::string dependsOnKey;
	std::string dependsOnCategory;
	std::vector<std::string> legacyKeys;
	uint32_t hdrWeightingID = 0xFFFFFFFF;  ///< Colour time-of-day only: ID of its ENB "<key>HDRWeighting" bool
};

class SettingManager
{
	friend class WeatherManager;

public:
	static SettingManager& GetSingleton();

	// Setting registration
	void RegisterBoolSetting(const std::string& key, const std::string& category,
		bool defaultValue, bool hasWeatherSupport = false);
	void RegisterFloatSetting(const std::string& key, const std::string& category,
		float defaultValue, float minValue = 0.0f, float maxValue = 10.0f, float step = 0.01f, bool hasWeatherSupport = false);
	void RegisterTimeOfDaySetting(const std::string& key, const std::string& category,
		float defaultValue, float minValue = 0.0f, float maxValue = 10.0f, float step = 0.01f, bool hasWeatherSupport = false);
	void RegisterColorTimeOfDaySetting(const std::string& key, const std::string& category,
		float3 defaultValue, bool hasWeatherSupport = false);

	template <typename T>
	T GetValue(SettingName key, SettingName category, bool rawValue = false);

	template <typename T>
	T GetValue(uint32_t id, bool rawValue = false);

	template <typename T>
	void SetValue(uint32_t id, const T& value);

	uint32_t GetSettingID(SettingName key, SettingName category) const;

	float GetInterpolatedTimeOfDayValue(SettingName key, SettingName category);
	float3 GetInterpolatedColorTimeOfDayValue(SettingName key, SettingName category);

	const Setting* GetSettingInfo(SettingName key, SettingName category) const;
	/** @brief The setting with this ID, or null. */
	const Setting* GetSettingInfo(uint32_t id) const;

	/** @brief One stored value without weather blending, and which periods its file defines. */
	struct StoredValue
	{
		SettingValue value;
		uint8_t definedMask = AllPeriodsMask;
	};
	/** @brief The enbseries.ini value (weatherID 0) or one weather's value; an undefined weather reports the base value and mask 0. */
	StoredValue GetStoredValue(uint32_t id, uint32_t weatherID) const;
	/** @brief Writes a stored value; a weather write goes to every weather sharing that weather's file. */
	void SetStoredValue(uint32_t id, uint32_t weatherID, const StoredValue& stored);
	std::vector<std::string> GetSettingsByCategory(const std::string& category) const;
	bool CategoryHasWeatherSupport(const std::string& category) const;
	void SetCategoryExteriorOnly(const std::string& category, bool exteriorOnly);
	bool IsCategoryExteriorOnly(const std::string& category) const;

	/** @brief Every category in registration order. */
	std::vector<std::string> GetCategories() const;

	void SetCategoryDependency(const std::string& category, const std::string& dependsOnKey, const std::string& dependsOnCategory);
	/** @brief The {key, category} of the bool setting that switches a category on, or empty strings when it has none. */
	std::pair<std::string, std::string> GetCategoryDependency(const std::string& category) const;
	void SetSettingDependency(const std::string& key, const std::string& category, const std::string& dependsOnKey, const std::string& dependsOnCategory);
	void SetSettingLegacyKey(const std::string& key, const std::string& category, const std::string& legacyKey);
	bool IsCategoryEnabled(const std::string& category);
	bool IsSettingEnabled(const std::string& key, const std::string& category);

	// Weather integration
	/** @brief True when EnableMultipleWeathers is on, so weather-aware settings read and write the weather files. */
	bool IsWeatherSystemEnabled() const;

	/** @brief What weather-aware and time-of-day reads blend by. */
	struct Factors
	{
		std::array<float, 4> timeOfDay1{};
		std::array<float, 4> timeOfDay2{};
		uint32_t currentWeatherID = 0;
		uint32_t lastWeatherID = 0;
		float weatherBlend = 0.0f;

		bool IsInterior() const { return timeOfDay2[2] + timeOfDay2[3] > 0.5f; }
		bool operator==(const Factors&) const = default;
	};
	/** @brief The render side's, for every read outside ScopedFactors. */
	void SetFactors(const Factors& a_factors);

	/**
	 * @brief Makes reads on this thread blend by a_factors, which must outlive the scope, instead of the shared ones, which the render
	 * side sets for the snapshot it renders. Null changes nothing.
	 */
	class ScopedFactors
	{
	public:
		explicit ScopedFactors(const Factors* a_factors) :
			previous(threadFactors)
		{
			if (a_factors)
				threadFactors = a_factors;
		}
		~ScopedFactors() { threadFactors = previous; }
		ScopedFactors(const ScopedFactors&) = delete;
		ScopedFactors& operator=(const ScopedFactors&) = delete;

	private:
		const Factors* previous;
	};

	/**
	 * @brief Pins weather-aware reads on this thread to a fixed blend between the last (0) and current (1)
	 * weather for its lifetime, so a weather's colours can be graded with that weather's own preset values.
	 */
	class ScopedWeatherBlend
	{
	public:
		explicit ScopedWeatherBlend(float a_weatherBlend) :
			previous(threadWeatherBlend)
		{
			threadWeatherBlend = std::clamp(a_weatherBlend, 0.0f, 1.0f);
		}
		~ScopedWeatherBlend() { threadWeatherBlend = previous; }
		ScopedWeatherBlend(const ScopedWeatherBlend&) = delete;
		ScopedWeatherBlend& operator=(const ScopedWeatherBlend&) = delete;

	private:
		float previous;
	};
	void LoadWeatherSettings(const std::vector<uint32_t>& weatherIDs, const std::string& filePath);
	/** @brief Writes the weather's changed values; the saved snapshot advances only when every write succeeds. @return False when a write failed. */
	bool SaveWeatherSettings(const std::string& weatherKey, const std::string& filePath);
	/** @brief SaveWeatherSettings for each weather file. @return False when any write failed. */
	bool SaveAllWeatherSettings();
	void ReloadAllWeatherSettings();

	// File I/O
	void LoadFromFile(const std::string& filePath);
	/** @brief Writes the changed base values; the saved snapshot advances only when every write succeeds. @return False when a write failed. */
	bool SaveToFile(const std::string& filePath);

	// Effect save/load coordination
	void Load();
	/** @brief Saves enbseries.ini and every weather file. @return False when any write failed. */
	bool Save();

	// Weather ignore settings management
	bool GetIgnoreWeatherSystem(const std::string& category) const;
	bool GetIgnoreWeatherSystemInterior(const std::string& category) const;
	void SetIgnoreWeatherSystem(const std::string& category, bool ignore);
	void SetIgnoreWeatherSystemInterior(const std::string& category, bool ignore);

private:
	struct CategorySettings
	{
		std::unordered_map<std::string, uint32_t> settings;  // key -> ID
		std::vector<std::string> settingOrder;
		bool ignoreWeatherSystem = false;
		bool ignoreWeatherSystemInterior = true;
		bool lastSavedIgnoreWeatherSystem = false;
		bool lastSavedIgnoreWeatherSystemInterior = true;
		bool exteriorOnly = false;
		std::string dependsOnKey;
		std::string dependsOnCategory;
	};

	/** @brief One weather's value and defined periods for each setting, by ID. */
	struct WeatherSettings
	{
		std::vector<SettingValue> values;
		// The periods the weather defines, in its file or by a UI edit. The others read the live enbseries.ini value
		// rather than the copy that values took when the weather file was loaded.
		std::vector<uint8_t> defined;

		uint8_t DefinedMask(uint32_t settingID) const { return settingID < defined.size() ? defined[settingID] : uint8_t{ 0 }; }
	};
	using WeatherMap = std::unordered_map<uint32_t, WeatherSettings>;

	// A setting keeps its ID, and a category its address, until the game exits: neither is ever removed.
	std::vector<Setting> allSettings;
	std::vector<const CategorySettings*> settingCategories;  // by setting ID
	std::unordered_map<uint64_t, uint32_t> settingIDs;       // by NameHash
	std::unordered_map<std::string, CategorySettings> categories;
	std::vector<std::string> categoryOrder;
	WeatherMap weathers;
	WeatherMap lastSavedWeathers;

	const Factors& BlendFactors() const { return threadFactors ? *threadFactors : factors; }

	Factors factors;
	static inline thread_local float threadWeatherBlend = -1.0f;
	static inline thread_local const Factors* threadFactors = nullptr;
	uint32_t multipleWeathersSettingID = 0xFFFFFFFF;

	mutable std::shared_mutex mutex;

	void RegisterSettingInternal(Setting& setting);
	void LoadWeatherIgnoreSettings(const std::string& filePath);
	bool IsWeatherSystemEnabledInternal() const;
	static uint64_t NameHash(SettingName key, SettingName category) { return Util::Fnv1a{}.Mix(category.hash).Mix(key.hash).Value(); }
	/** @brief The weather's settings, or null. */
	static const WeatherSettings* FindWeather(const WeatherMap& map, uint32_t weatherID);
	/** @brief The setting as the weather sees it: its defined periods over the live enbseries.ini value. A null weather defines none. */
	template <typename T>
	T ResolveWeatherValue(const WeatherSettings* weather, uint32_t settingID) const;
	/** @brief The weather's settings, grown to cover every setting with the base values, none defined. Caller holds the unique lock. */
	WeatherSettings& WeatherSettingsFor(uint32_t weatherID);

	template <typename T>
	T GetValueInternal(uint32_t id, bool rawValue = false) const;
	template <typename T>
	void SetValueInternal(uint32_t id, const T& value);
	uint32_t GetSettingIDInternal(SettingName key, SettingName category) const;

	float ComputeTimeOfDayInterpolation(const TimeOfDayValue& value) const;
	/** @brief Blends the periods by time-of-day weight; hdrWeighting also scales each weight by the period colour's luminance. */
	float3 ComputeColorTimeOfDayInterpolation(const ColorTimeOfDayValue& value, bool hdrWeighting) const;
	/** @return Bitmask of the periods the file set under any of its keys; scalars set every bit. */
	uint8_t LoadSettingFromFile(const std::string& filePath, const std::string& section, const std::string& key, Setting& setting);
	/** @brief Writes the setting; time-of-day types write only the periods in periodMask. @return False when a value write failed. */
	bool SaveSettingToFile(const std::string& filePath, const std::string& section, const std::string& key, const Setting& setting, uint8_t periodMask = AllPeriodsMask);
};