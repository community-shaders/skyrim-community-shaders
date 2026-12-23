// What the game runs with: environment.json, features.json, settings.json, the loaded DLLs, the load order and the player's place.

#include "SectionsInternal.h"

#include "DxvkLoader.h"
#include "Feature.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/FileSystem.h"

#include <Psapi.h>

#include <algorithm>

namespace Diagnostics::Sections
{
	namespace
	{
		using Fill = std::function<void(json&)>;
		std::vector<Fill> environmentParts, featureParts;

		std::string Environment()
		{
			json j;
			j["cs"] = { { "version", Plugin::VERSION.string() }, { "build", std::string(Plugin::BUILD_DESCRIBE) }, { "label", Util::GetBuildLabel() } };
			j["game"] = { { "runtime", std::string(magic_enum::enum_name(REL::Module::GetRuntime())) }, { "version", REL::Module::get().version().string() } };
			j["gpu"] = globals::state ? globals::state->adapterDescription : std::string{};
			try {
				j["device"] = DeviceJson();
			} catch (const std::exception& e) {
				j["device"] = fmt::format("failed: {}", e.what());
			}
			j["dxvk"] = { { "loaded", DxvkLoader::IsLoaded() }, { "nativeRequested", DxvkLoader::NativeModeRequested() } };
			FILETIME created{}, exited{}, kernel{}, user{};
			if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
				FILETIME now{};
				GetSystemTimeAsFileTime(&now);
				const auto ticks = [](FILETIME a_time) { return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime; };
				j["uptimeSeconds"] = (ticks(now) - ticks(created)) / 10'000'000ull;
				j["cpuSeconds"] = { { "user", ticks(user) / 1e7 }, { "kernel", ticks(kernel) / 1e7 } };
			}
			for (const auto& fill : environmentParts)
				fill(j);
			return j.dump(1);
		}

		/** @brief Every feature, loaded or not. */
		std::string Features()
		{
			json list = json::array();
			for (auto* feature : Feature::GetFeatureList()) {
				if (!feature)
					continue;
				const auto shortName = feature->GetShortName();
				list.push_back({ { "name", feature->GetName() }, { "shortName", shortName }, { "loaded", feature->loaded }, { "version", feature->version },
					{ "core", feature->IsCore() }, { "disabled", globals::state && globals::state->IsFeatureDisabled(shortName) } });
			}
			json j;
			j["features"] = std::move(list);
			for (const auto& fill : featureParts)
				fill(j);
			return j.dump(1);
		}

		std::string Settings()
		{
			json settings;
			if (globals::state)
				globals::state->SaveToJson(settings);
			return settings.dump(1);
		}

		std::string FileVersion(const std::wstring& a_path)
		{
			DWORD handle = 0;
			const auto size = GetFileVersionInfoSizeW(a_path.c_str(), &handle);
			if (!size)
				return {};
			std::vector<std::byte> data(size);
			VS_FIXEDFILEINFO* info = nullptr;
			UINT length = 0;
			if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info)
				return {};
			return fmt::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
		}

		std::string Lower(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		/** @brief The loaded DLLs, with game-folder paths shown relative. */
		std::string Modules()
		{
			std::vector<HMODULE> modules(1024);
			DWORD needed = 0;
			const auto process = GetCurrentProcess();
			if (!EnumProcessModules(process, modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed))
				return "EnumProcessModules failed\n";
			modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			const auto gameDir = Lower(Util::PathHelpers::ToUtf8(std::filesystem::path(exe).parent_path())) + "\\";
			std::vector<std::string> lines;
			for (auto module : modules) {
				wchar_t path[MAX_PATH]{};
				if (!GetModuleFileNameW(module, path, MAX_PATH))
					continue;
				auto text = Util::PathHelpers::ToUtf8(path);
				if (Lower(text).starts_with(gameDir))
					text = text.substr(gameDir.size());
				lines.push_back(fmt::format("{}  {}", text, FileVersion(path)));
			}
			std::ranges::sort(lines);
			std::string out;
			for (const auto& line : lines)
				out += line + '\n';
			return out;
		}

		std::string LoadOrder()
		{
			std::string out;
			auto* data = CS_ENGINE_READ(Data, CapturePoint, RE::TESDataHandler::GetSingleton());
			if (!data)
				return out;
			const auto list = [&](RE::TESFile** a_files, std::uint32_t a_count, std::string_view a_kind) {
				for (std::uint32_t i = 0; a_files && i < a_count; ++i)
					if (a_files[i])
						out += fmt::format("{} {:3} {}\n", a_kind, i, a_files[i]->fileName);
			};
			list(data->GetLoadedMods(), data->GetLoadedModCount(), "full ");
			list(data->GetLoadedLightMods(), data->GetLoadedLightModCount(), "light");
			return out;
		}

		std::string Location()
		{
			json j = json::object();
			if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton())) {
				const auto& position = player->GetPosition();
				j["position"] = { position.x, position.y, position.z };
				if (auto* cell = player->GetParentCell())
					j["cell"] = { { "formId", fmt::format("{:08X}", cell->GetFormID()) }, { "editorId", cell->GetFormEditorID() ? cell->GetFormEditorID() : "" },
						{ "interior", cell->IsInteriorCell() }, { "flags", fmt::format("{:04X}", cell->cellFlags.underlying()) } };
				if (auto* world = player->GetWorldspace())
					j["worldspace"] = { { "formId", fmt::format("{:08X}", world->GetFormID()) }, { "editorId", world->GetFormEditorID() ? world->GetFormEditorID() : "" },
						{ "flags", fmt::format("{:02X}", world->flags.underlying()) } };
			}
			// Whether the place shows a sky: what the engine holds, and what CS's shaders and passes make of it.
			if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky))
				j["sky"] = { { "mode", sky->mode.underlying() }, { "hideSky", sky->flags.any(RE::Sky::Flags::kHideSky) },
					{ "rootCulled", sky->root && sky->root->GetAppCulled() }, { "noSky", Util::IsInterior() } };
			return j.dump(1);
		}
	}

	void AddToEnvironment(Fill a_fill) { environmentParts.push_back(std::move(a_fill)); }
	void AddToFeatures(Fill a_fill) { featureParts.push_back(std::move(a_fill)); }

	void RegisterEnvironment()
	{
		using Capture::Moment, Capture::Thread;
		Capture::RegisterSnapshot("environment.json", Thread::Render, Moment::End, [](std::string_view) { return Environment(); });
		Capture::RegisterSnapshot("features.json", Thread::Render, Moment::End, [](std::string_view) { return Features(); });
		Capture::RegisterSnapshot("settings.json", Thread::Render, Moment::End, [](std::string_view) { return Settings(); });
		Capture::RegisterSnapshot("modules.txt", Thread::Worker, Moment::End, [](std::string_view) { return Modules(); });
		Capture::RegisterSnapshot("loadorder.txt", Thread::Game, Moment::End, [](std::string_view) { return LoadOrder(); });
		Capture::RegisterSnapshot("location.json", Thread::Game, Moment::End, [](std::string_view) { return Location(); });
	}
}
