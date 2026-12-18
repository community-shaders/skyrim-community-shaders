#pragma once

// Which import of an index buffer a geometry slot holds, and the draw sites' check of it against the index pool.
// Contents numbers are GpuResources' generations. Addresses cannot tell two meshes apart, since the device gives a freed buffer's
// address to the next one.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace SceneRenderer::Direct
{
	/** @brief Per geometry slot of a_geometries (the tables'), its index buffer's contents. 0 without one. */
	template <class Geometries>
	std::vector<std::uint64_t> IndexContentsOf(const Geometries& a_geometries)
	{
		std::vector<std::uint64_t> contents(a_geometries.size());
		for (std::size_t g = 0; g < contents.size(); ++g)
			contents[g] = a_geometries[g].indexContents;
		return contents;
	}

	/**
	 * @brief Per geometry slot, the first index of its pool range (a_slotFirst), or a_noRange when the range does not hold what a set was
	 * resolved against (a_resolved, IndexContentsOf). Once streaming reassigns a slot, the old sequence would read past its vertex
	 * buffer and fault, so such draws wait for a newer set. Returns how many slots do.
	 */
	template <class Range>
	std::uint32_t CurrentFirsts(std::span<const std::uint64_t> a_resolved, std::span<const Range> a_ranges, std::span<const std::uint32_t> a_slotFirst,
		std::uint32_t a_noRange, std::vector<std::uint32_t>& a_firsts)
	{
		std::uint32_t stale = 0;
		a_firsts.assign(a_slotFirst.size(), a_noRange);
		for (std::size_t g = 0; g < a_slotFirst.size(); ++g) {
			if (a_slotFirst[g] == a_noRange || g >= a_resolved.size() || !a_resolved[g])
				continue;
			if (g < a_ranges.size() && a_ranges[g].contents == a_resolved[g])
				a_firsts[g] = a_slotFirst[g];
			else
				++stale;
		}
		return stale;
	}
}
