#include "WeatherManager.h"
#include "Snapshot/EngineReads.h"

#include "EffectManager.h"
#include "PresetManager.h"
#include "SettingManager.h"
#include <Windows.h>
#include <charconv>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <string_view>

WeatherManager& WeatherManager::GetSingleton()
{
	static WeatherManager instance;
	return instance;
}

void WeatherManager::Initialize()
{
	LoadWeatherList();
	LoadLocationWeather();
}

void WeatherManager::LoadWeatherList()
{
	std::filesystem::path weatherListPath = PresetManager::GetSingleton().GetENBSeriesPath() / "_weatherlist.ini";
	weatherEntries.clear();
	weatherIDMap.clear();

	if (!std::filesystem::exists(weatherListPath)) {
		logger::warn("[WeatherManager] _weatherlist.ini not found at {}", weatherListPath.string());
		return;
	}

	// Use GetPrivateProfileString to enumerate sections
	std::string weatherListPathStr = weatherListPath.string();

	// Get all section names
	constexpr DWORD bufferSize = 32768;
	std::vector<char> buffer(bufferSize);
	DWORD result = GetPrivateProfileSectionNamesA(buffer.data(), bufferSize, weatherListPathStr.c_str());

	if (result == 0 || result == bufferSize - 2) {
		logger::error("[WeatherManager] Failed to read sections from _weatherlist.ini");
		return;
	}

	// Parse section names (null-separated strings)
	std::vector<char> weatherIDs(bufferSize);
	const char* ptr = buffer.data();
	while (*ptr != '\0') {
		std::string sectionName = ptr;
		ptr += sectionName.length() + 1;

		// Skip non-weather sections
		if (sectionName.find("WEATHER") != 0) {
			continue;
		}

		// Get filename
		char fileName[MAX_PATH] = {};
		GetPrivateProfileStringA(sectionName.c_str(), "FileName", "", fileName, MAX_PATH, weatherListPathStr.c_str());
		if (strlen(fileName) == 0) {
			continue;  // Skip empty weather entries
		}

		// Get weather IDs
		const DWORD length = GetPrivateProfileStringA(sectionName.c_str(), "WeatherIDs", "", weatherIDs.data(), bufferSize, weatherListPathStr.c_str());
		if (length == 0)
			continue;
		if (length == bufferSize - 1) {
			logger::warn("[WeatherManager] WeatherIDs too long in {}", sectionName);
			continue;
		}

		WeatherEntry entry;
		entry.fileName = fileName;
		ParseWeatherIDs(weatherIDs.data(), entry.weatherIDs);

		weatherEntries[sectionName] = std::move(entry);
		for (uint32_t weatherID : weatherEntries[sectionName].weatherIDs) {
			weatherIDMap[weatherID] = sectionName;
		}
	}

	// Keep the last section for each ID in the lists used by settings, effects and saves.
	for (auto& [sectionName, entry] : weatherEntries) {
		std::erase_if(entry.weatherIDs, [&](uint32_t id) { return weatherIDMap.at(id) != sectionName; });
		if (entry.weatherIDs.empty())
			continue;

		std::filesystem::path weatherFilePath = PresetManager::GetSingleton().GetENBSeriesPath() / entry.fileName;
		if (std::filesystem::exists(weatherFilePath)) {
			SettingManager::GetSingleton().LoadWeatherSettings(entry.weatherIDs, weatherFilePath.string());
		} else {
			logger::warn("[WeatherManager] Weather file not found: {}", weatherFilePath.string());
		}
	}
}

WeatherManager::WeatherEntry* WeatherManager::FindWeatherEntry(uint32_t weatherID)
{
	auto it = weatherIDMap.find(weatherID);
	if (it != weatherIDMap.end()) {
		auto entryIt = weatherEntries.find(it->second);
		if (entryIt != weatherEntries.end()) {
			return &entryIt->second;
		}
	}
	return nullptr;
}

void WeatherManager::ParseWeatherIDs(const std::string& weatherIDsStr, std::vector<uint32_t>& weatherIDs)
{
	weatherIDs.clear();

	std::stringstream ss(weatherIDsStr);
	std::string token;

	while (std::getline(ss, token, ',')) {
		// Trim whitespace
		token.erase(0, token.find_first_not_of(" \t"));
		token.erase(token.find_last_not_of(" \t") + 1);

		if (!token.empty()) {
			try {
				uint32_t weatherID = ParseHexID(token);
				if (weatherID != 0) {
					weatherIDs.push_back(weatherID);
				}
			} catch (const std::exception& e) {
				logger::warn("[WeatherManager] Failed to parse weather ID '{}': {}", token, e.what());
			}
		}
	}
}

uint32_t WeatherManager::ParseHexID(const std::string& hexStr)
{
	constexpr auto whitespace = " \t\r\n\f\v";
	const auto first = hexStr.find_first_not_of(whitespace);
	if (first == std::string::npos)
		return 0;

	std::string_view token(hexStr.data() + first, hexStr.find_last_not_of(whitespace) - first + 1);
	if (token.starts_with("0x") || token.starts_with("0X"))
		token.remove_prefix(2);

	uint32_t id = 0;
	const auto end = token.data() + token.size();
	const auto result = std::from_chars(token.data(), end, id, 16);
	if (result.ec != std::errc() || result.ptr != end)
		throw std::invalid_argument("Invalid hexadecimal form ID");

	return id & LocalFormIDMask;
}

void WeatherManager::LoadLocationWeather()
{
	std::filesystem::path locationWeatherPath = PresetManager::GetSingleton().GetENBSeriesPath() / "_locationweather.ini";
	// Built here and published once: Effects11::Capture reads it on the game thread meanwhile.
	auto map = std::make_shared<LocationWeatherMap>();
	struct Publish
	{
		std::atomic<std::shared_ptr<const LocationWeatherMap>>& target;
		std::shared_ptr<LocationWeatherMap>& map;
		~Publish() { target.store(std::move(map), std::memory_order_release); }
	} publish{ locationWeatherMap, map };

	if (!std::filesystem::exists(locationWeatherPath)) {
		logger::info("[WeatherManager] _locationweather.ini not found, location weather disabled");
		return;
	}

	std::string pathStr = locationWeatherPath.string();

	constexpr DWORD bufferSize = 32768;
	std::vector<char> buffer(bufferSize);
	DWORD result = GetPrivateProfileSectionNamesA(buffer.data(), bufferSize, pathStr.c_str());

	if (result == 0 || result == bufferSize - 2) {
		logger::error("[WeatherManager] Failed to read sections from _locationweather.ini");
		return;
	}

	const char* ptr = buffer.data();
	while (*ptr != '\0') {
		std::string sectionName = ptr;
		ptr += sectionName.length() + 1;

		uint32_t worldSpaceID = 0;
		try {
			worldSpaceID = ParseHexID(sectionName) & LocalFormIDMask;
		} catch (...) {
			continue;
		}

		std::vector<char> sectionBuffer(bufferSize);
		DWORD sectionResult = GetPrivateProfileSectionA(sectionName.c_str(), sectionBuffer.data(), bufferSize, pathStr.c_str());

		if (sectionResult == 0 || sectionResult == bufferSize - 2) {
			continue;
		}

		const char* entryPtr = sectionBuffer.data();
		while (*entryPtr != '\0') {
			std::string entry = entryPtr;
			entryPtr += entry.length() + 1;

			if (entry.empty() || entry[0] == '/' || entry[0] == ';') {
				continue;
			}

			size_t eqPos = entry.find('=');
			if (eqPos == std::string::npos) {
				continue;
			}

			std::string locationStr = entry.substr(0, eqPos);
			std::string weatherStr = entry.substr(eqPos + 1);

			try {
				uint32_t locationID = ParseHexID(locationStr) & LocalFormIDMask;
				uint32_t fakeWeatherID = ParseHexID(weatherStr);
				if (locationID != 0 && fakeWeatherID != 0) {
					(*map)[worldSpaceID][locationID] = fakeWeatherID;
				}
			} catch (...) {
				continue;
			}
		}
	}

	logger::info("[WeatherManager] Loaded location weather for {} worldspaces", map->size());
}

uint32_t WeatherManager::GetEffectiveWeatherID(uint32_t actualWeatherID)
{
	auto& effectManager = EffectManager::GetSingleton();
	if (!SettingManager::GetSingleton().GetValue<bool>(effectManager.ids.enableLocationWeather)) {
		return actualWeatherID;
	}

	const auto locations = locationWeatherMap.load(std::memory_order_acquire);
	if (!locations || locations->empty()) {
		return actualWeatherID;
	}

	// Called from Effects11::Capture, on the game thread.
	auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	if (!player) {
		return actualWeatherID;
	}

	RE::TESObjectCELL* parentCell = nullptr;
	try {
		parentCell = player->GetParentCell();
	} catch (...) {
		return actualWeatherID;
	}

	if (!parentCell) {
		return actualWeatherID;
	}

	uint32_t worldSpaceID = 0;
	uint32_t locationID = 0;

	try {
		if (auto worldSpace = parentCell->GetRuntimeData().worldSpace) {
			worldSpaceID = worldSpace->GetFormID() & LocalFormIDMask;
		}

		if (auto location = parentCell->GetLocation()) {
			locationID = location->GetFormID() & LocalFormIDMask;
		}
	} catch (...) {
		return actualWeatherID;
	}

	if (locationID == 0) {
		return actualWeatherID;
	}

	auto worldIt = locations->find(worldSpaceID);
	if (worldIt == locations->end()) {
		return actualWeatherID;
	}

	auto locIt = worldIt->second.find(locationID);
	if (locIt != worldIt->second.end()) {
		return locIt->second;
	}

	return actualWeatherID;
}

uint32_t WeatherManager::GetWeatherIndex(uint32_t weatherID) const
{
	auto& effectManager = EffectManager::GetSingleton();
	if (!SettingManager::GetSingleton().GetValue<bool>(effectManager.ids.enableMultipleWeathers)) {
		return 0;
	}

	auto it = weatherIDMap.find(weatherID);
	if (it == weatherIDMap.end()) {
		return 0;
	}

	// LoadWeatherList only keeps sections starting with "WEATHER", e.g. WEATHER002 -> 2
	const std::string& sectionName = it->second;
	constexpr size_t prefixLength = sizeof("WEATHER") - 1;
	uint32_t index = 0;
	const char* sectionEnd = sectionName.data() + sectionName.size();
	const auto result = std::from_chars(sectionName.data() + prefixLength, sectionEnd, index);
	return result.ec == std::errc() && result.ptr == sectionEnd ? index : 0;
}

std::unordered_map<std::string, std::string> WeatherManager::GetWeatherFiles() const
{
	std::unordered_map<std::string, std::string> result;

	for (const auto& [sectionName, entry] : weatherEntries) {
		std::string weatherFilePath = (PresetManager::GetSingleton().GetENBSeriesPath() / entry.fileName).string();
		for (uint32_t weatherID : entry.weatherIDs) {
			result["weather_" + std::to_string(weatherID)] = weatherFilePath;
		}
	}

	return result;
}