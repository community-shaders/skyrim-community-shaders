#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

// Which of a feature's settings are the user's own, as plain JSON: the arithmetic of the layers defaults, Baseline packs, user edits.
// Free of the game and of the features, so a CPU test covers it (tests/SettingsEdits).
namespace Util::Settings
{
	/** @brief Writes overlay onto target, merging objects key by key; any other value replaces, so a setting
	 *  whose shape changed (unlike json::update) never throws. */
	inline void MergeSettings(nlohmann::json& target, const nlohmann::json& overlay)
	{
		if (!target.is_object() || !overlay.is_object()) {
			target = overlay;
			return;
		}
		for (const auto& [key, value] : overlay.items()) {
			if (const auto found = target.find(key); found != target.end())
				MergeSettings(*found, value);
			else
				target[key] = value;
		}
	}

	/** @brief Equality that tolerates float noise: JSON stores float64 while features hold float32. */
	inline bool ValuesMatch(const nlohmann::json& lhs, const nlohmann::json& rhs)
	{
		if (lhs.is_number() && rhs.is_number()) {
			const double lhsValue = lhs.get<double>();
			const double rhsValue = rhs.get<double>();
			return std::abs(lhsValue - rhsValue) <= std::max(1e-6, std::abs(rhsValue) * 1e-5);
		}
		if (lhs.is_array() && rhs.is_array()) {
			if (lhs.size() != rhs.size())
				return false;
			for (size_t index = 0; index < lhs.size(); ++index)
				if (!ValuesMatch(lhs[index], rhs[index]))
					return false;
			return true;
		}
		if (lhs.is_object() && rhs.is_object()) {
			if (lhs.size() != rhs.size())
				return false;
			for (const auto& [key, value] : lhs.items())
				if (const auto found = rhs.find(key); found == rhs.end() || !ValuesMatch(value, *found))
					return false;
			return true;
		}
		return lhs == rhs;
	}

	/** @brief Whether edits set any setting the pack data also sets. */
	inline bool SharesSettings(const nlohmann::json& edits, const nlohmann::json& packData)
	{
		for (const auto& [key, value] : packData.items()) {
			const auto found = edits.find(key);
			if (found == edits.end())
				continue;
			if (!value.is_object() || !found->is_object() || SharesSettings(*found, value))
				return true;
		}
		return false;
	}

	/** @brief Removes from edits every setting the pack data sets, and any group left empty. */
	inline void RemoveSharedSettings(nlohmann::json& edits, const nlohmann::json& packData)
	{
		for (const auto& [key, value] : packData.items()) {
			const auto found = edits.find(key);
			if (found == edits.end())
				continue;
			if (value.is_object() && found->is_object()) {
				RemoveSharedSettings(*found, value);
				if (!found->empty())
					continue;
			}
			edits.erase(found);
		}
	}

	/** @brief The parts of current that differ from base: objects compare key by key, anything else whole. */
	inline nlohmann::json DiffFromBase(const nlohmann::json& current, const nlohmann::json& base)
	{
		nlohmann::json diff = nlohmann::json::object();
		if (!current.is_object())
			return diff;
		for (const auto& [key, value] : current.items()) {
			const auto found = base.find(key);
			if (found == base.end()) {
				diff[key] = value;
			} else if (value.is_object() && found->is_object()) {
				if (auto nested = DiffFromBase(value, *found); !nested.empty())
					diff[key] = std::move(nested);
			} else if (!ValuesMatch(value, *found)) {
				diff[key] = value;
			}
		}
		return diff;
	}

	/** @brief The parts of current at the settings shape names: objects key by key, anything else whole. */
	inline nlohmann::json SelectSettings(const nlohmann::json& current, const nlohmann::json& shape)
	{
		nlohmann::json selected = nlohmann::json::object();
		if (!current.is_object() || !shape.is_object())
			return selected;
		for (const auto& [key, value] : shape.items()) {
			const auto found = current.find(key);
			if (found == current.end())
				continue;
			if (value.is_object() && found->is_object()) {
				if (auto nested = SelectSettings(*found, value); !nested.empty())
					selected[key] = std::move(nested);
			} else {
				selected[key] = *found;
			}
		}
		return selected;
	}

	/** @brief The edits of a feature that the user handed back to the layers. */
	struct ReleasedEdits
	{
		bool all = false;         // the whole feature
		nlohmann::json settings;  // else an object whose keys name the settings
	};

	/**
	 * @brief A feature's edits to save: what differs from its base, what changed since the last save or load, and the settings the user's
	 * file already holds, each at its current value, less the edits handed back.
	 * @param base Its defaults with the enabled Baseline packs applied.
	 */
	inline nlohmann::json EditsToSave(const nlohmann::json& current, const nlohmann::json& base, const nlohmann::json& storedEdits, const ReleasedEdits& released)
	{
		if (released.all)
			return DiffFromBase(current, base);

		// A choice the user made stays theirs when it equals the base: the base moves when packs or their files change.
		nlohmann::json saved = base;
		MergeSettings(saved, storedEdits);
		nlohmann::json edits = DiffFromBase(current, saved);
		MergeSettings(edits, SelectSettings(current, storedEdits));
		RemoveSharedSettings(edits, released.settings);
		// Whatever differs from the base is an edit, released or not.
		MergeSettings(edits, DiffFromBase(current, base));
		return edits;
	}
}
