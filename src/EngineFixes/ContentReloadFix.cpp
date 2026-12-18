#include "ContentReloadFix.h"

#include "Utils/Runtime.h"
#include "Utils/Switches.h"

#include <fstream>
#include <unordered_set>

namespace
{
	// AE 1.6.1170: LoadFiles' (13753) call to the master check (13960) of each active plugin.
	constexpr std::uintptr_t kMasterCheckCall = 0xFF;

	// The activation prompt's callback object: the plugins it offers, entries of two BSFixedStrings with the file name second.
	constexpr std::size_t kOfferedData = 0x38;
	constexpr std::size_t kOfferedCount = 0x48;
	constexpr std::size_t kOfferedStride = 0x10;
	constexpr std::size_t kOfferedName = 0x8;

	bool g_guard = true;

	bool CallsTo(std::uintptr_t a_site, std::uintptr_t a_target)
	{
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
		if (bytes[0] != 0xE8)
			return false;
		std::int32_t displacement = 0;
		std::memcpy(&displacement, bytes + 1, sizeof(displacement));
		return a_site + 5 + static_cast<std::intptr_t>(displacement) == a_target;
	}

	std::string Lower(std::string_view a_text)
	{
		std::string lower(a_text);
		std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return lower;
	}

	/** @brief The masters a plugin's TES4 header names, read from Data. Empty when the file cannot be read. */
	std::vector<std::string> ReadMasters(const std::string& a_plugin)
	{
		std::vector<std::string> masters;
		std::ifstream file(std::filesystem::path("Data") / a_plugin, std::ios::binary);
		char record[24]{};
		if (!file.read(record, sizeof(record)) || std::memcmp(record, "TES4", 4) != 0)
			return masters;
		std::uint32_t remaining = 0;
		std::memcpy(&remaining, record + 4, sizeof(remaining));
		std::uint32_t extended = 0;  // an XXXX subrecord gives the size of the next one
		while (remaining >= 6) {
			char type[4];
			std::uint16_t size16 = 0;
			if (!file.read(type, 4) || !file.read(reinterpret_cast<char*>(&size16), 2))
				break;
			remaining -= 6;
			const std::uint32_t size = extended ? extended : size16;
			extended = 0;
			if (size > remaining)
				break;
			std::string data(size, '\0');
			if (size && !file.read(data.data(), size))
				break;
			remaining -= size;
			if (std::memcmp(type, "XXXX", 4) == 0 && size == 4)
				std::memcpy(&extended, data.data(), 4);
			else if (std::memcmp(type, "MAST", 4) == 0)
				masters.emplace_back(data.c_str());
		}
		return masters;
	}

	/** @brief The plugin files in the data folder, active or not, lower case. */
	std::unordered_set<std::string> DataFiles()
	{
		std::unordered_set<std::string> names;
		if (auto* data = RE::TESDataHandler::GetSingleton()) {
			for (const auto* file : data->files) {
				if (file)
					names.insert(Lower(file->fileName));
			}
		}
		return names;
	}

	/** @brief The first master a_plugin needs, directly or through its masters, that is not in the data folder; empty if none. */
	std::string MissingMaster(const std::string& a_plugin, const std::unordered_set<std::string>& a_files, std::unordered_set<std::string>& a_checked)
	{
		if (!a_checked.insert(Lower(a_plugin)).second)
			return {};
		for (const auto& master : ReadMasters(a_plugin)) {
			if (!a_files.contains(Lower(master)))
				return master;
			if (auto missing = MissingMaster(master, a_files, a_checked); !missing.empty())
				return missing;
		}
		return {};
	}

	struct ActivatePrompt
	{
		static void thunk(void* a_callback, bool a_yes)
		{
			if (g_guard && a_yes && a_callback) {
				const auto* base = static_cast<const std::byte*>(a_callback);
				const auto* entries = *reinterpret_cast<const std::byte* const*>(base + kOfferedData);
				const auto count = *reinterpret_cast<const std::uint32_t*>(base + kOfferedCount);
				const auto files = DataFiles();
				std::unordered_set<std::string> checked;
				std::string refused;
				for (std::uint32_t i = 0; entries && i < count; ++i) {
					const auto& name = *reinterpret_cast<const RE::BSFixedString*>(entries + i * kOfferedStride + kOfferedName);
					if (!name.c_str() || !*name.c_str())
						continue;
					if (auto missing = MissingMaster(name.c_str(), files, checked); !missing.empty())
						refused += fmt::format("{}{} (needs {})", refused.empty() ? "" : ", ", name.c_str(), missing);
				}
				if (!refused.empty()) {
					logger::warn(
						"[Engine Fixes] Content Reload: the save's inactive plugins include ones whose masters are not in the data "
						"folder: {}. Activating them would reload every plugin and stop there with no forms loaded, so the answer is "
						"No, and the game asks whether to load the save without them",
						refused);
					a_yes = false;
				}
			}
			func(a_callback, a_yes);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct MasterCheck
	{
		static bool thunk(RE::TESFile* a_file)
		{
			const bool ok = func(a_file);
			if (!ok && a_file) {
				std::string missing;
				std::uint32_t index = 0;
				for (const char* master : a_file->masters) {
					if (index >= a_file->masterCount || !a_file->masterPtrs || !a_file->masterPtrs[index])
						missing += fmt::format("{}{}", missing.empty() ? "" : ", ", master ? master : "?");
					++index;
				}
				logger::error(
					"[Engine Fixes] Content Reload: {} has masters that are not in the data folder ({}); the engine stops loading "
					"plugins here and the game has no forms",
					a_file->fileName, missing.empty() ? "none named" : missing);
			}
			return ok;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void ContentReloadFix::Install()
{
	// The activation prompt is AE's. Its callback and LoadFiles' call site were checked on AE 1.6.1170 only.
	if (!Util::Runtime::Gate(GetName(), Util::Runtime::kAe1170))
		return;

	const auto masterSite = REL::ID(13753).address() + kMasterCheckCall;
	if (!CallsTo(masterSite, REL::ID(13960).address())) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code at LoadFiles' master check (another mod)", GetName());
		return;
	}

	g_guard = !Switches::Off("CS_CONTENT_RELOAD");
	if (!g_guard)
		logger::info("[Engine Fixes] {} off (CS_CONTENT_RELOAD=0): the game activates plugins whose masters are missing", GetName());

	stl::detour_thunk<ActivatePrompt>(REL::ID(442594).address());
	stl::write_thunk_call<MasterCheck>(masterSite);
}
