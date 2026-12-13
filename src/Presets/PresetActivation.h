#pragma once

#include "Utils/FileSystem.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>

// Mirrors Open Shaders' PresetActivation.h and PresetContent::Describe: scene presets stack unless they set the same address differently.
namespace PresetActivation
{
	using Footprint = std::map<std::string, nlohmann::json>;
	inline constexpr const char* kDefaultAlternative = "exclusive/default-pack";

	/** @brief Whether scene, record or exclusive payloads conflict, independent of Base Settings priority. */
	inline bool Conflicts(const Footprint& first, const Footprint& second)
	{
		for (const auto& [key, value] : first)
			if (const auto other = second.find(key); !key.starts_with("base/") && other != second.end() && (key.starts_with("exclusive/") || value != other->second))
				return true;
		return false;
	}

	/** @brief Marks a shipped default pack as an alternative to the others, so only one of them is composed. */
	inline void MarkDefaultAlternative(Footprint& footprint, const std::string& id)
	{
		footprint[kDefaultAlternative] = id;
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

	/** @brief Flattens setting objects while keeping arrays and scalar values indivisible. */
	inline void CollectValues(const nlohmann::json& values, const std::string& prefix, Footprint& result, bool root = true)
	{
		if (!values.is_object()) {
			result[prefix] = values;
			return;
		}
		for (const auto& [key, value] : values.items())
			if (!root || !key.starts_with('_')) {
				nlohmann::json::json_pointer pointer;
				pointer /= key;
				CollectValues(value, prefix + pointer.to_string(), result, false);
			}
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
			const auto context = PathKey(relative.parent_path());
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
				auto owner = relative.parent_path();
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
