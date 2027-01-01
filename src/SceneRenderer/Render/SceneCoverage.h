#pragma once

// What the world holds that the adopted scene does not: the newest scene tree version against the geometries the adopted publication
// tracked. A load's hold waits for the difference, since nobody draws those objects.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace SceneRenderer::SceneCoverage
{
	/** @brief A publication's geometries, as keys that are never dereferenced. Only publications made during a load's hold bring them. */
	using Tracked = ankerl::unordered_dense::set<const void*>;

	/** @brief Render thread or game half. The newest category capture's nodes and roots, as keys. What hangs under them is the scene. */
	void SetCategories(std::vector<const void*> a_keys);

	struct Missing
	{
		std::uint32_t formID = 0;  // its owner's
		std::string name;
	};
	struct Result
	{
		std::uint32_t world = 0;     // geometries under the categories
		std::uint32_t missing = 0;   // of those, attached before a_before and not in a_tracked
		std::vector<Missing> first;  // of missing
	};
	/**
	 * @brief Any thread. Walks the tree, a few milliseconds for a full world. An attached object is in the scene a few frames later, so
	 * only those from before a_before (SceneCapture::NextSequence) count as missing.
	 */
	Result Compare(const Tracked& a_tracked, std::uint64_t a_before, std::size_t a_samples);
}
