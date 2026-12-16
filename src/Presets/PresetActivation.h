#pragma once

#include "Utils/FileSystem.h"
#include "Utils/Form.h"
#include "Utils/SceneBlend.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <span>
#include <string>

// Mirrors Open Shaders' PresetActivation.h and PresetContent::Describe: pipeline-neutral packs stack unless they set the same address differently.
namespace PresetActivation
{
	using Footprint = std::map<std::string, nlohmann::json>;

	/** @brief Whether both set a scene, record or control address to different values; Baseline values never conflict. */
	inline bool Conflicts(const Footprint& first, const Footprint& second)
	{
		for (const auto& [key, value] : first)
			if (const auto other = second.find(key); !key.starts_with("base/") && other != second.end() && value != other->second)
				return true;
		return false;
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

	/** @brief A form key spelled the way scene discovery keys its context, so equivalent spellings share addresses. */
	inline std::string CanonicalFormKey(const std::string& formKey)
	{
		const auto components = Util::ParseSpid(formKey);
		if (components.localFormId == 0)
			return formKey;
		// Resolved without SpidToFormId, which logs every miss, and discovery describes every pack.
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (const auto* form = handler && !components.pluginName.empty() ? handler->LookupForm(components.localFormId, components.pluginName) : nullptr)
			return Util::FormIdToSpid(form->GetFormID());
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

	/**
	 * @brief Merges the sceneControl handoff defaults of every enabled scene pack with the user's choices.
	 * @param enabled Enabled scene pack ids; may include the active pack.
	 * @param activePackId The pipeline owner. Its defaults go on last so they win over stacked packs'.
	 * @param sceneControlOverrides The user's saved choices per pack id; only the active pack's apply, on top.
	 * @param readDefaults Returns a pack's manifest sceneControl object for an id, or a non-object to skip it.
	 */
	inline nlohmann::json ResolveSceneControl(std::span<const std::string> enabled, const std::string& activePackId,
		const nlohmann::json& sceneControlOverrides, auto readDefaults)
	{
		auto sceneControl = nlohmann::json::object();
		const auto merge = [&](const std::string& id) {
			if (const auto defaults = readDefaults(id); defaults.is_object())
				sceneControl.update(defaults);
		};
		for (const auto& id : enabled)
			if (id != activePackId)
				merge(id);
		merge(activePackId);
		// The packs' choices are defaults; the user's own win.
		if (const auto overrides = sceneControlOverrides.find(activePackId); overrides != sceneControlOverrides.end() && overrides->is_object())
			sceneControl.update(*overrides);
		return sceneControl;
	}
}
