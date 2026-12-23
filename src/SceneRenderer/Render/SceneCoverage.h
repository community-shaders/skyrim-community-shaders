#pragma once

// What the world holds that the adopted scene does not: the newest scene tree version's geometries under the scene's categories, against
// the geometries the adopted publication's pass had tracked. A load's hold waits for the difference, since nobody draws those objects.
// No engine passes are involved.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace SceneRenderer::SceneCoverage
{
	/** @brief Every geometry a publication's pass tracked, with why DCLF does not draw it (Ineligible), or 0. The keys are never dereferenced. */
	using Tracked = ankerl::unordered_dense::map<const void*, std::uint8_t>;

	/** @brief Any thread. While wanted, each publication brings its Tracked (ScenePublication::tracked), which costs the scene lane a copy when it changed. */
	void Want(bool a_wanted);
	bool Wanted();

	/** @brief Render thread, or the game half: the newest category capture's nodes and roots, as keys. What hangs under them is the scene. */
	void SetCategories(std::vector<const void*> a_keys);

	struct Missing
	{
		const void* geometry = nullptr;  // a key, never dereferenced: nothing holds the object once Compare returns
		std::uint32_t formID = 0;        // its owner's
		std::uint64_t attached = 0;      // its newest attach's number (SceneCapture::NextSequence)
		std::string name;                // read while Compare's tree reader held the object
	};
	struct Result
	{
		std::uint32_t world = 0;    // the geometries in the world under the categories
		std::uint32_t missing = 0;  // of those, the ones attached before a_before that a_tracked lacks
		std::uint32_t later = 0;    // the ones attached since that it lacks
		std::vector<Missing> first;  // of missing
	};
	/**
	 * @brief Any thread. Walks the tree's newest version, a few milliseconds for a full world. At most a_samples in Result::first.
	 * The game attaches objects all the time, and each is in the scene a few frames later, so only those before a_before
	 * (SceneCapture::NextSequence) count as missing.
	 */
	Result Compare(const Tracked& a_tracked, std::uint64_t a_before, std::size_t a_samples);
}
