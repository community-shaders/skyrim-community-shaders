#pragma once

// Index ranges an entry draws instead of its whole index list, such as object LOD's visible segments. No ranges draw nothing.

#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Api
{
	struct EntryRange
	{
		std::uint32_t firstIndex = 0;
		std::uint32_t indexCount = 0;
		// The range's geometry slot key, unique while the shape lives. Null for a whole range.
		const void* key = nullptr;
		// Compares triangles only: when the engine rebuilds the runs (AE 76791), the same range can come back with another key.
		bool operator==(const EntryRange& a_other) const { return firstIndex == a_other.firstIndex && indexCount == a_other.indexCount; }
	};

	/** @brief What a feature keeps of a geometry's renderer data. The geometry's record owns it. */
	class GeometryCopy
	{
	public:
		virtual ~GeometryCopy() = default;
		/** @brief Whether a_other is a copy of the same data. It can be another feature's: use CopyAs. */
		virtual bool Same(const GeometryCopy& a_other) const = 0;
	};

	/** @brief a_copy as the feature's own type, or null when it is another feature's. */
	template <class T>
	const T* CopyAs(const GeometryCopy* a_copy)
	{
		return dynamic_cast<const T*>(a_copy);
	}

	inline bool SameCopies(const std::shared_ptr<const GeometryCopy>& a_left, const std::shared_ptr<const GeometryCopy>& a_right)
	{
		return a_left == a_right || (a_left && a_right && a_left->Same(*a_right));
	}

	inline bool EntryRangesWhole(std::uint32_t a_triangles, const std::vector<EntryRange>& a_ranges)
	{
		return a_ranges.size() == 1 && a_ranges[0].firstIndex == 0 && a_ranges[0].indexCount == a_triangles * 3u;
	}
}
