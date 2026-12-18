// The "feature" and "setting" commands: a feature switched on or off, and its settings JSON changed as the menu would.
#include "Testing/Internal.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Features/CameraLatencyFix/LateLook.h"
#	include "Snapshot/EngineReads.h"
#	include "Snapshot/FrameCamera.h"
#	include "Testing/Internal.h"

#	include "CSEditor/EditorWindow.h"
#	include "Features/CSEditor.h"
#	include "Feature.h"
#	include "Features/Effects11.h"
#	include "Features/Effects11/SettingManager.h"
#	include "Features/HDRDisplay.h"
#	include "Features/PostProcessing.h"
#	include "Features/ScreenshotFeature.h"
#	include "FlickerScope/FlickerScope.h"
#	include "Features/Upscaling.h"
#	include "Globals.h"
#	include "Input/InputThread.h"
#	include "Menu.h"
#	include "Profiler.h"
#	include "RenderGraph/Engine/Bink/Bink.h"
#	include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#	include "RenderGraph/Engine/Tripwire/ForeignDraws.h"
#	include "RenderGraph/Frame/Recipe.h"
#	include "SaveManager.h"
#	include "ShaderCache.h"
#	include "Simulation/Lane/Lane.h"
#	include "Simulation/Lane/Physics.h"
#	include "Snapshot/Publication.h"
#	include "StallProbe.h"
#	include "State.h"
#	include "Utils/Climate.h"
#	include "Utils/GameThread.h"
#	include "TextureStreaming/Streamer.h"
#	include "Vram/BlockTrim.h"
#	include "Vram/MemProbe.h"
#	include "Vram/SpillLab.h"
#	include "Vram/VramLedger.h"

#	include <atomic>
#	include <bit>
#	include <charconv>
#	include <cmath>
#	include <set>
#	include <sstream>
#	include <thread>

namespace Testing
{
	bool SetFeature(const std::string& a_arg, std::string& a_error)
	{
		// "<ShortName>=0|1".
		const auto equals = a_arg.rfind('=');
		if (equals == std::string::npos) {
			a_error = fmt::format("'{}' is not <ShortName>=0|1", a_arg);
			return false;
		}
		const std::string name = a_arg.substr(0, equals);
		const std::string value = a_arg.substr(equals + 1);
		const auto& list = Feature::GetFeatureList();
		if (std::ranges::none_of(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == name; })) {
			a_error = fmt::format("no feature '{}'", name);
			return false;
		}
		globals::state->SetFeatureDisabled(name, value == "0");
		return true;
	}

	namespace
	{
		// A key segment names an object member, or with "[n]" an array element. A member name matches with its spaces
		// dropped ("CODBloom" names "COD Bloom"). A segment absent from an object passes through the object's "settings"
		// member, which is where PostProcessing keeps each sub-effect's settings.
		json* FindSettingMember(json& a_object, std::string_view a_name, std::string& a_path)
		{
			if (!a_object.is_object())
				return nullptr;
			if (const auto exact = a_object.find(std::string(a_name)); exact != a_object.end()) {
				a_path += a_name;
				return &*exact;
			}
			const auto withoutSpaces = [](std::string_view a_text) {
				std::string out;
				std::ranges::copy_if(a_text, std::back_inserter(out), [](char a_char) { return a_char != ' '; });
				return out;
			};
			json* match = nullptr;
			for (auto& [key, member] : a_object.items()) {
				if (withoutSpaces(key) != a_name)
					continue;
				if (match)
					return nullptr;  // ambiguous
				match = &member;
				a_path += key;
			}
			if (match)
				return match;
			if (const auto nested = a_object.find("settings"); nested != a_object.end() && nested->is_object()) {
				const auto size = a_path.size();
				a_path += "settings.";
				if (auto* found = FindSettingMember(*nested, a_name, a_path))
					return found;
				a_path.resize(size);
			}
			return nullptr;
		}
	}

	/** @brief The value a_key ("a.b[3].c") names inside a_settings, or null. a_path gets the key with the names as stored. */
	json* FindSettingByKey(json& a_settings, std::string_view a_key, std::string& a_path)
	{
		json* current = &a_settings;
		std::size_t at = 0;
		while (at <= a_key.size()) {
			const auto end = std::min(a_key.find('.', at), a_key.size());
			const auto segment = a_key.substr(at, end - at);
			const auto bracket = segment.find('[');
			const auto name = segment.substr(0, bracket);
			if (name.empty())
				return nullptr;
			if (!a_path.empty())
				a_path += '.';
			current = FindSettingMember(*current, name, a_path);
			if (!current)
				return nullptr;
			// Then each "[n]" in turn.
			for (auto open = bracket; open != std::string_view::npos; open = segment.find('[', open)) {
				const auto close = segment.find(']', open);
				if (close == std::string_view::npos)
					return nullptr;
				std::size_t index = 0;
				const auto digits = segment.substr(open + 1, close - open - 1);
				const auto [parsedEnd, error] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
				if (digits.empty() || error != std::errc{} || parsedEnd != digits.data() + digits.size() || !current->is_array() || index >= current->size())
					return nullptr;
				current = &(*current)[index];
				a_path += fmt::format("[{}]", index);
				open = close + 1;
				if (open < segment.size() && segment[open] != '[')
					return nullptr;
			}
			at = end + 1;
		}
		return current;
	}

	namespace
	{
		/** @brief Whether a_value can replace a_current: the same JSON type, any number for a number. A null setting takes anything. */
		bool SameSettingType(const json& a_current, const json& a_value)
		{
			if (a_current.is_null())
				return true;
			if (a_current.is_number() && a_value.is_number())
				return true;
			return a_current.type() == a_value.type();
		}

		/** @brief Loads a_settings into a_feature. A throw puts a_previous back and reports it as a_error. */
		bool ApplySettings(Feature& a_feature, json& a_settings, json& a_previous, std::string& a_error)
		{
			try {
				a_feature.LoadSettings(a_settings);
				return true;
			} catch (const std::exception& e) {
				a_error = fmt::format("{} refused the settings: {}", a_feature.GetShortName(), e.what());
			}
			try {
				a_feature.LoadSettings(a_previous);
			} catch (...) {
				a_error += " (its previous settings could not be put back)";
			}
			return false;
		}

		/** @brief "<ShortName>={...}": a_object merged into the feature's settings JSON, applied once, as a preset button writes. */
		bool SetSettings(const std::string& a_name, const std::string& a_object, std::string& a_error)
		{
			const auto& list = Feature::GetFeatureList();
			const auto found = std::ranges::find_if(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == a_name; });
			if (found == list.end()) {
				a_error = fmt::format("no feature '{}'", a_name);
				return false;
			}
			const auto patch = json::parse(a_object, nullptr, false);
			if (patch.is_discarded() || !patch.is_object() || patch.empty()) {
				a_error = fmt::format("'{}' is not a JSON object of settings", a_object);
				return false;
			}
			json settings;
			(*found)->SaveSettings(settings);
			if (!settings.is_object()) {
				a_error = fmt::format("{} has no settings object", a_name);
				return false;
			}
			json previous = settings;
			for (const auto& [key, value] : patch.items()) {
				if (!settings.contains(key)) {
					a_error = fmt::format("{} has no setting '{}'", a_name, key);
					return false;
				}
				if (!SameSettingType(settings[key], value)) {
					a_error = fmt::format("{}.{} holds a {}, not a {}", a_name, key, settings[key].type_name(), value.type_name());
					return false;
				}
				settings[key] = value;
			}
			if (!ApplySettings(**found, settings, previous, a_error))
				return false;
			logger::info("[TEST] settings {} = {}", a_name, patch.dump());
			return true;
		}
	}

	bool SetSetting(const std::string& a_arg, std::string& a_error)
	{
		// "<ShortName>.<key>=<JSON value>", one setting written as a menu widget writes it (through the feature's settings JSON).
		// The key may be a path into nested objects and arrays, "PostProcessing.CODBloom.MipBlendFactor[3]=0.2".
		// "<ShortName>={...}" writes several settings at once, as a preset button does: the object is merged into the settings.
		const auto equals = a_arg.find('=');
		if (const auto dot = a_arg.find('.'); equals != std::string::npos && (dot == std::string::npos || dot > equals))
			return SetSettings(a_arg.substr(0, equals), a_arg.substr(equals + 1), a_error);
		const auto dot = a_arg.find('.');
		if (dot == std::string::npos || equals == std::string::npos || equals < dot) {
			a_error = fmt::format("'{}' is not <feature>.<key>=<value> or <feature>={{...}}", a_arg);
			return false;
		}
		const auto name = a_arg.substr(0, dot);
		const auto key = a_arg.substr(dot + 1, equals - dot - 1);
		const auto& list = Feature::GetFeatureList();
		const auto found = std::ranges::find_if(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == name; });
		if (found == list.end()) {
			a_error = fmt::format("no feature '{}'", name);
			return false;
		}
		json settings;
		(*found)->SaveSettings(settings);
		std::string path;
		json* target = nullptr;
		if (settings.is_object() && settings.contains(key)) {
			target = &settings[key];  // the flat form, whatever the key holds
			path = key;
		} else {
			target = FindSettingByKey(settings, key, path);
		}
		if (!target) {
			a_error = fmt::format("{} has no setting '{}'", name, key);
			return false;
		}
		const auto value = json::parse(a_arg.substr(equals + 1), nullptr, false);
		if (value.is_discarded()) {
			a_error = fmt::format("'{}' is not a JSON value", a_arg.substr(equals + 1));
			return false;
		}
		if (!SameSettingType(*target, value)) {
			a_error = fmt::format("{}.{} holds a {}, not a {}", name, path, target->type_name(), value.type_name());
			return false;
		}
		json previous = settings;
		*target = value;
		if (!ApplySettings(**found, settings, previous, a_error))
			return false;
		logger::info("[TEST] setting {}.{} = {}", name, path, value.dump());
		return true;
	}
}

#endif
