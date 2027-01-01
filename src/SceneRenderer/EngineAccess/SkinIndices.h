#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

// Which of a skin's triangles the engine draws, as one index list. A skin's partitions index one vertex buffer and the whole skin's
// bones, so their lists can be drawn together.
namespace SceneRenderer::SkinIndices
{
	/** @brief The index counts drawn at LOD levels 1, 2 and 3: a level draws a prefix of the list. Level 0 draws nothing. */
	using LevelEnds = std::array<std::uint32_t, 3>;

	struct Part
	{
		std::span<const std::uint16_t> indices;
		std::uint8_t lodByte = 0;
		std::uint32_t Count() const { return static_cast<std::uint32_t>(indices.size()); }
	};

	// NiSkinPartition::Unk_25 (AE 71151) draws partition i when this table is non-zero at (index + singleLevel * 4) * 3 + the
	// partition's LOD byte (+0x42). Read from AE 388631, which nothing writes. SE has the same bytes.
	inline constexpr std::array<std::uint8_t, 24> kLodTable{ 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
	inline constexpr std::uint32_t kNeverDrawn = 3;

	/**
	 * @brief The first of the levels above 0 that draws a partition, less one, or kNeverDrawn. Level n draws LOD bytes below n. A byte
	 * past 2 reads on in the engine's table at level 3, which every shape without LOD draws with, so it counts as 2 where that is set.
	 */
	inline constexpr std::uint32_t LevelOf(std::uint8_t a_lodByte)
	{
		if (a_lodByte <= 2)
			return a_lodByte;
		const std::size_t at = 3 * 3 + a_lodByte;
		return at >= kLodTable.size() || kLodTable[at] ? 2u : kNeverDrawn;
	}

	/** @brief Whether dismember flag a_part shows its partition. A skin without flags, or with too few, shows the rest. */
	inline bool Shown(std::span<const std::uint8_t> a_shown, std::size_t a_part) { return a_part >= a_shown.size() || a_shown[a_part]; }

	/** @brief The indices each level draws. a_part(i) gives partition i's Part, or anything else with its Count() and lodByte. */
	template <class F>
	LevelEnds EndsOf(std::size_t a_parts, F&& a_part, std::span<const std::uint8_t> a_shown)
	{
		LevelEnds ends{};
		for (std::size_t i = 0; i < a_parts; ++i) {
			const auto& part = a_part(i);
			if (Shown(a_shown, i))
				for (std::uint32_t level = LevelOf(part.lodByte); level < ends.size(); ++level)
					ends[level] += part.Count();
		}
		return ends;
	}

	/** @brief The drawn partitions' indices, those of a lower level first, else in the engine's order. */
	template <class F>
	std::vector<std::uint16_t> Merge(std::size_t a_parts, F&& a_part, std::span<const std::uint8_t> a_shown)
	{
		std::vector<std::uint16_t> out;
		out.reserve(EndsOf(a_parts, a_part, a_shown).back());
		for (std::uint32_t level = 0; level < kNeverDrawn; ++level)
			for (std::size_t i = 0; i < a_parts; ++i) {
				const Part part = a_part(i);
				if (Shown(a_shown, i) && LevelOf(part.lodByte) == level)
					out.insert(out.end(), part.indices.begin(), part.indices.end());
			}
		return out;
	}
}
