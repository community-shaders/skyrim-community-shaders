#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class WeatherManager
{
public:
	static WeatherManager& GetSingleton();

	struct WeatherEntry
	{
		std::string fileName;  ///< below the preset's folder (PresetPath::NameInside)
		std::vector<uint32_t> weatherIDs;
	};

	/** @brief Reads the active preset's lists, and the settings of the weathers they name. Render side. */
	void Initialize();

	/** @brief Any thread. Looks up a listed weather independently of EnableMultipleWeathers. Null when it is not listed; weathers of one
	 *  section get the same entry. */
	std::shared_ptr<const WeatherEntry> FindWeatherEntry(uint32_t weatherID) const;

	/// @brief Gets the effective weather ID, checking for location-based overrides first.
	/// @param actualWeatherID The real weather form ID from the game
	/// @return Location-mapped weather ID if applicable, otherwise the actual weather ID
	uint32_t GetEffectiveWeatherID(uint32_t actualWeatherID);

	/// @brief Gets the ENB SDK weather index of a weather ID: N for its [WEATHERnnn] section.
	/// @return 0 when the weather is not listed or EnableMultipleWeathers is off ("weather not captured")
	uint32_t GetWeatherIndex(uint32_t weatherID) const;

	/** @brief Render side; valid until the next Initialize. */
	const std::unordered_map<std::string, WeatherEntry>& GetWeatherEntries() const { return lists.load(std::memory_order_acquire)->entries; }

	std::unordered_map<std::string, std::string> GetWeatherFiles() const;

	/** @brief Drops the load-order index; ENB weather list and location keys are matched without it. */
	static constexpr uint32_t LocalFormIDMask = 0x00FFFFFF;

private:
	struct Lists
	{
		std::unordered_map<std::string, WeatherEntry> entries;  ///< by section name
		std::unordered_map<uint32_t, std::string> sections;     ///< weather ID -> section name
		/** @brief Worldspace ID -> location ID -> fake weather ID */
		std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> locations;
	};
	// The editor's reload (render side) replaces them whole while the game thread reads them.
	std::atomic<std::shared_ptr<const Lists>> lists{ std::make_shared<const Lists>() };

	void ReadWeatherList(Lists& a_lists);
	void ReadLocationWeather(Lists& a_lists);

	void ParseWeatherIDs(const std::string& weatherIDsStr, std::vector<uint32_t>& weatherIDs);
	uint32_t ParseHexID(const std::string& hexStr);
};