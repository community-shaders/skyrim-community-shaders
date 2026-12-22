#pragma once

#include "SceneRenderer/Runtime/KeptState.h"

#include <cstdint>
#include <vector>

namespace SceneRenderer
{
	struct BindlessPlacement;

	/**
	 * @brief Which of the rows that the draws read an upload changed last, for who keeps something made from them on the GPU.
	 *
	 * It is filled from the journals the uploads send the rows by, so no writer can be missing: a row that is not marked there does not
	 * reach the GPU either. A row past the end of the GPU's buffers counts as changed until a larger buffer holds it.
	 */
	class DrawnChanges
	{
	public:
		/** @brief The upload these are of. They count up from 1. */
		std::uint64_t Upload() const { return upload; }

		bool PalettesSince(std::uint64_t a_first, std::uint64_t a_count, std::uint64_t a_upload) const { return palettes.Since(a_first, a_count, a_upload); }
		bool PlacementSince(std::uint32_t a_slot, std::uint64_t a_upload) const { return placements.Since(a_slot, 1, a_upload); }
		bool ShadingSince(std::uint32_t a_slot, std::uint64_t a_upload) const { return shading.Since(a_slot, 1, a_upload); }
		/** @brief A slot's placement as the render draws it, but for late poses. Null when there is none. */
		const BindlessPlacement* Placement(std::uint32_t a_slot) const;

	private:
		friend class FrameValues;
		struct Rows
		{
			std::vector<std::uint32_t> changed;  // by row: the last upload that changed it
			std::uint64_t held = 0;              // rows the GPU's buffers have
			std::uint64_t all = ~0ull;           // the last upload that may have changed any
			std::uint64_t journal = 0;           // the content epoch the last upload saw. 0: none

			bool Since(std::uint64_t a_first, std::uint64_t a_count, std::uint64_t a_upload) const;
			void Mark(std::uint64_t a_first, std::uint64_t a_count, std::uint64_t a_upload);
			template <class Kept>
			void Follow(const Kept& a_rows, std::uint64_t a_upload);
		};
		std::uint64_t upload = 0;
		Rows placements, palettes, shading;
		org::async::KeptElements<BindlessPlacement> rows;
	};
}
