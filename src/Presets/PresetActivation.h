#pragma once

#include "Utils/FileSystem.h"
#include "Utils/Form.h"
#include "Utils/SceneBlend.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <ranges>
#include <string>

// Mirrors Open Shaders' PresetActivation.h and PresetContent::Describe: pipeline-neutral packs stack, and an address two packs set differently is a conflict the load order settles.
namespace PresetActivation
{
	using Footprint = std::map<std::string, nlohmann::json>;
	/// Pack id → the addresses that pack sets.
	using PackFootprints = std::map<std::string, Footprint>;

	/** @brief The scene and record addresses both set to different values; Baseline values are left out. */
	inline auto ConflictingAddresses(const Footprint& first, const Footprint& second)
	{
		return first | std::views::filter([&second](const auto& entry) {
			const auto other = second.find(entry.first);
			return !entry.first.starts_with("base/") && other != second.end() && entry.second != other->second;
		}) | std::views::keys;
	}

	/** @brief Normalizes payload addresses without narrowing Unicode filenames. */
	inline std::string PathKey(const std::filesystem::path& path)
	{
		auto key = Util::PathHelpers::ToUtf8(path);
		std::ranges::replace(key, '\\', '/');
		std::ranges::transform(key, key.begin(), [](unsigned char c) { return static_cast<char>(c < 0x80 ? std::tolower(c) : c); });
		return key;
	}

	/** @brief Whether a relative file belongs to a native scene context. */
	inline bool IsSceneFile(const std::filesystem::path& relative)
	{
		if (relative.empty() || relative.has_root_path() || std::ranges::any_of(relative, [](const auto& part) { return part == ".."; }) || relative.extension() != ".json")
			return false;
		const auto first = Util::PathHelpers::ToUtf8(*relative.begin());
		return first == "InteriorOnly" || first == "TimeOfDay" || first == "Weather" || first == "Locations";
	}

	/** @brief Reads a scene payload's declared feature or its legacy filename suffix. */
	inline std::string SceneFeatureName(const std::filesystem::path& relative, const nlohmann::json& document)
	{
		if (const auto feature = document.find("_feature"); feature != document.end()) {
			if (!feature->is_string())
				return {};
			if (!feature->get_ref<const std::string&>().empty())
				return feature->get<std::string>();
		}
		const auto stem = Util::PathHelpers::ToUtf8(relative.stem());
		const auto split = stem.rfind('_');
		return split == std::string::npos ? std::string{} : stem.substr(split + 1);
	}

	/// Matches the runtime scene collector's bound, past which a pack file would exhaust the stack.
	constexpr size_t kMaxNesting = 32;

	/** @brief Flattens setting objects while keeping arrays, scalars and state blends indivisible. */
	inline void CollectValues(const nlohmann::json& values, const std::string& prefix, Footprint& result, size_t depth = 0)
	{
		if (!values.is_object() || (depth > 0 && SceneBlend::IsValid(values))) {
			result[prefix] = values;
			return;
		}
		if (depth >= kMaxNesting)
			return;
		for (const auto& [key, value] : values.items())
			if (depth > 0 || !key.starts_with('_')) {
				nlohmann::json::json_pointer pointer;
				pointer /= key;
				CollectValues(value, prefix + pointer.to_string(), result, depth + 1);
			}
	}

	/// Stands in for a resolved key's plugin. No folder name can contain it, so an unresolved key never shares a resolved form's address.
	constexpr auto kResolvedPlugin = "*";

	/** @brief The full form ID a form key names, so spellings scene discovery resolves to one form share addresses. */
	inline std::string CanonicalFormKey(const std::string& formKey)
	{
		const auto components = Util::ParseSpid(formKey);
		if (components.localFormId == 0)
			return formKey;
		// Reads only the load order, never a form, since the conflict scan's worker can overlap a save load.
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (const auto formId = handler && !components.pluginName.empty() ? handler->LookupFormID(components.localFormId, components.pluginName) : 0)
			return Util::FormatSpid(formId, kResolvedPlugin);
		return Util::FormatSpid(components.localFormId, components.pluginName);
	}

	/** @brief The relative path with a Weather or Locations form folder re-spelled by CanonicalFormKey. */
	inline std::filesystem::path CanonicalSceneContext(const std::filesystem::path& relative)
	{
		auto part = relative.begin();
		if ((*part != "Weather" && *part != "Locations") || std::next(part) == relative.end())
			return relative;
		std::filesystem::path result = *part;
		result /= Util::PathHelpers::FromUtf8(CanonicalFormKey(Util::PathHelpers::ToUtf8(*++part)));
		while (++part != relative.end())
			result /= *part;
		return result;
	}

	/** @brief Returns the exact setting and record addresses a native payload supplies. */
	inline Footprint Describe(const std::filesystem::path& relative, const nlohmann::json& document)
	{
		Footprint result;
		if (!document.is_object() || relative.empty() || relative.has_root_path())
			return result;
		const auto first = Util::PathHelpers::ToUtf8(*relative.begin());
		if (first == "Baseline")
			CollectValues(document, "base/" + Util::PathHelpers::ToUtf8(relative.stem()), result);
		else if (first == "Forms")
			result["record/" + PathKey(relative)] = document;
		else if (IsSceneFile(relative)) {
			const auto featureName = SceneFeatureName(relative, document);
			if (featureName.empty())
				return result;
			const auto canonical = CanonicalSceneContext(relative);
			const auto context = PathKey(canonical.parent_path());
			const auto metadata = document.find("_metadata");
			Footprint values;
			CollectValues(document, "", values);
			for (const auto& [path, value] : values) {
				nlohmann::json state{ { "value", value }, { "deleted", false }, { "transition", nullptr } };
				if (metadata != document.end() && metadata->is_object()) {
					for (const auto& [key, field] : { std::pair{ "entryDeletions", "deleted" }, std::pair{ "entryTransitions", "transition" } })
						if (const auto entries = metadata->find(key); entries != metadata->end() && entries->is_object()) {
							const nlohmann::json::json_pointer pointer(path);
							if (entries->contains(pointer))
								state[field] = entries->at(pointer);
						}
				}
				result["scene/" + context + "/" + featureName + path] = std::move(state);
			}
			if (metadata != document.end() && metadata->is_object()) {
				auto owner = canonical.parent_path();
				if ((first == "Weather" || first == "Locations") && std::distance(owner.begin(), owner.end()) > 2)
					owner = owner.parent_path();
				for (const auto key : { "timeOfDayEnabled", "targetType" })
					if (metadata->contains(key))
						result["context/" + PathKey(owner) + "/" + key] = metadata->at(key);
			}
		}
		return result;
	}
}
