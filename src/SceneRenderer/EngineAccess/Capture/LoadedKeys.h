#pragma once

// Which parts of a capture taken at a load still hold at its attach. No engine types: the CPU tests compile it.

#include "SceneRenderer/EngineAccess/Capture/WriteStamps.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer
{
	/** @brief A read of a capture that waits for its attach: a_stamp() copies the counters of what a_read() reads (WriteStamps::Of). */
	template <class Stamp, class Read>
	void StampThenRead(Stamp&& a_stamp, Read&& a_read)
	{
		a_stamp();
		a_read();
	}

	/** @brief The objects a capture read, each with its counters from before its first field was read. */
	template <class Stamps>
	struct LoadedKeys
	{
		using Stamp = typename Stamps::Stamp;
		struct Key
		{
			const void* key = nullptr;
			Stamp stamp;
		};
		static constexpr std::uint32_t kNoMaterial = ~0u;
		struct Property : Key
		{
			std::uint32_t material = kNoMaterial;  // into materials
			bool unread = false;                   // it named a material that could not be read at the load
		};

		// The nodes below the root, the geometries and their skins. Only the loaded subtree holds them.
		std::vector<Key> structure;
		// Copies of one model share these, so another copy's load can write them while this one waits.
		std::vector<Property> properties;
		std::vector<Key> alphas;
		std::vector<Key> materials;
	};

	/** @brief What an attach does with a loaded capture. */
	struct LoadedVerdict
	{
		bool refused = false;                   // capture the subtree again
		std::vector<std::uint32_t> properties;  // else these records again, each with the material it names now
		std::vector<std::uint32_t> alphas;      // and these
		std::vector<std::uint8_t> materials;    // 1 for each material that a property not read again names
	};

	/**
	 * @brief Judges a_keys. Ask after the attach took its number: every write numbered below it is seen here, and what is read again because
	 * of the answer is read after the number, as a capture's fields are. A write numbered above it is replayed over either.
	 *
	 * A property whose own key moved may name another material than at the load. It is read again with the one it names now, and the
	 * capture of the old one is only used for properties that still name it. A property whose material alone moved is read again too, since
	 * its record copies some of the material's fields.
	 * @param a_changed Whether the material at an index no longer holds for a reason its key does not show.
	 */
	template <class Stamps, class Changed>
	LoadedVerdict JudgeLoaded(const Stamps& a_stamps, const LoadedKeys<Stamps>& a_keys, Changed&& a_changed)
	{
		LoadedVerdict verdict;
		const auto moved = [&](const auto& a_key) { return a_stamps.Moved(a_key.key, a_key.stamp); };
		if (std::ranges::any_of(a_keys.structure, moved)) {
			verdict.refused = true;
			return verdict;
		}
		std::vector<std::uint8_t> movedMaterials(a_keys.materials.size(), 0);
		for (std::size_t i = 0; i < a_keys.materials.size(); ++i)
			movedMaterials[i] = moved(a_keys.materials[i]) || a_changed(i);
		verdict.materials.resize(a_keys.materials.size(), 0);
		for (std::uint32_t i = 0; i < a_keys.properties.size(); ++i) {
			const auto& property = a_keys.properties[i];
			const bool named = property.material != LoadedKeys<Stamps>::kNoMaterial;
			if (property.unread || moved(property) || (named && movedMaterials[property.material]))
				verdict.properties.push_back(i);
			else if (named)
				verdict.materials[property.material] = 1;
		}
		for (std::uint32_t i = 0; i < a_keys.alphas.size(); ++i)
			if (moved(a_keys.alphas[i]))
				verdict.alphas.push_back(i);
		return verdict;
	}

	/**
	 * @brief An attach's use of the capture with a_keys, after it took its number (JudgeLoaded). False for a write below the root, or when the
	 * root's children are not those of the load. a_attach has:
	 * - Changed(i): JudgeLoaded's a_changed.
	 * - Root(), which reads the root again and says whether it still has the children it had.
	 * - Alpha(i) and Property(i), which read those again, a property with the material it names now.
	 * - Material(i), which takes a material's capture that still holds.
	 */
	template <class Stamps, class Attach>
	bool UseLoaded(const Stamps& a_stamps, const LoadedKeys<Stamps>& a_keys, Attach& a_attach)
	{
		const auto verdict = JudgeLoaded(a_stamps, a_keys, [&](std::size_t a_at) { return a_attach.Changed(a_at); });
		if (verdict.refused || !a_attach.Root())
			return false;
		for (const auto at : verdict.alphas)
			a_attach.Alpha(at);
		for (const auto at : verdict.properties)
			a_attach.Property(at);
		for (std::size_t i = 0; i < verdict.materials.size(); ++i)
			if (verdict.materials[i])
				a_attach.Material(i);
		return true;
	}
}
