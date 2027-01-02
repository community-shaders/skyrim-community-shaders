#include "SectionsInternal.h"

#include "Feature.h"
#include "Globals.h"
#include "RenderGraph/Mode.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Modules.h"
#include "Utils/WinApi.h"

#include <Psapi.h>

#include <algorithm>

namespace Diagnostics::Sections
{
	namespace
	{
		using Fill = std::function<void(json&)>;
		std::vector<Fill> environmentParts;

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
			j["graphicsMode"] = fmt::format("{}{}", RenderGraph::Mode::Name(RenderGraph::Mode::Current()), RenderGraph::Mode::Lockstep() ? ", lockstep" : "");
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
			return Capture::JsonText(j);
		}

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
			return Capture::JsonText(j);
		}

		std::string Settings()
		{
			json settings;
			if (globals::state)
				globals::state->SaveToJson(settings);
			return Capture::JsonText(settings);
		}

		/** @brief The game folder's DLLs are shown relative to it. */
		std::string Modules()
		{
			std::vector<HMODULE> modules(1024);
			DWORD needed = 0;
			const auto process = GetCurrentProcess();
			if (!EnumProcessModules(process, modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed))
				return "EnumProcessModules failed\n";
			modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
			const auto gameDir = Util::ToLower(Util::PathHelpers::ToUtf8(std::filesystem::path(Util::ModulePath(GetModuleHandleW(nullptr))).parent_path())) + "\\";
			std::vector<std::string> lines;
			for (auto module : modules) {
				const auto path = Util::ModulePath(module);
				if (path.empty())
					continue;
				auto text = Util::PathHelpers::ToUtf8(path);
				if (Util::ToLower(text).starts_with(gameDir))
					text = text.substr(gameDir.size());
				const auto version = Util::GetDllVersion(path);
				lines.push_back(fmt::format("{}  {}", text, version ? version->string(".") : std::string{}));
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
			auto* data = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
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
			if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
				const auto& position = player->GetPosition();
				j["position"] = { position.x, position.y, position.z };
				if (auto* cell = player->GetParentCell())
					j["cell"] = { { "formId", fmt::format("{:08X}", cell->GetFormID()) }, { "editorId", cell->GetFormEditorID() ? cell->GetFormEditorID() : "" },
						{ "interior", cell->IsInteriorCell() }, { "flags", fmt::format("{:04X}", cell->cellFlags.underlying()) } };
				if (auto* world = player->GetWorldspace())
					j["worldspace"] = { { "formId", fmt::format("{:08X}", world->GetFormID()) }, { "editorId", world->GetFormEditorID() ? world->GetFormEditorID() : "" },
						{ "flags", fmt::format("{:02X}", world->flags.underlying()) } };
			}
			// CS takes interior cells and worldspaces flagged 0x20 or 0x40 as having no sky (Util::IsInterior).
			if (const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky))
				j["sky"] = { { "mode", sky->mode.underlying() }, { "hideSky", sky->flags.any(RE::Sky::Flags::kHideSky) },
					{ "rootCulled", sky->root && sky->root->GetAppCulled() } };
			return Capture::JsonText(j);
		}
	}

	void AddToEnvironment(Fill a_fill) { environmentParts.push_back(std::move(a_fill)); }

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
