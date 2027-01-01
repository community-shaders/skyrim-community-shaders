#pragma once

// PortalPrograms.hlsli's evaluation on the CPU, with the shader's arithmetic and comparisons. Any thread. It includes nothing of the
// engine, because the CPU tests build it.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

namespace DCLF::Portals
{
	// NiAVObject::Flag's kAlwaysDraw, kPreProcessedNode and kNotVisible. PortalPrograms.hlsli has the same.
	inline constexpr std::uint32_t kPortalNodeAlwaysDraw = 1u << 11;
	inline constexpr std::uint32_t kPortalNodePreprocessed = 1u << 12;
	inline constexpr std::uint32_t kPortalNodeNotVisible = 1u << 20;

	/** @brief Reads 0 past the end, so a malformed stream fails the walk's checks and never reads outside. */
	struct CheckedWords
	{
		std::span<const std::uint32_t> words;
		std::uint32_t operator[](std::size_t a_at) const { return a_at < words.size() ? words[a_at] : 0u; }
		float Float(std::size_t a_at) const { return std::bit_cast<float>((*this)[a_at]); }
	};

	/** @brief PortalTest for the main camera's programs: 1 in view, 0 culled, -1 no program. a_nodeFlags holds the kPortalNode bits. */
	int PortalTestCpu(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags);

	/** @brief One program's compound test alone, in the programs at word a_base: no view planes, room flags or cull mode. */
	bool PortalProgramWalk(std::span<const std::uint32_t> a_words, std::size_t a_base, std::uint32_t a_program, const float a_centre[3], float a_radius);

	/** @brief PortalTestCpu over a_count bounds of one program, 16 at a time. It relies on PortalBytecode::Lower's forward topological order. */
	void PortalTestCpuBatch(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float* a_x, const float* a_y, const float* a_z, const float* a_r,
		const std::uint16_t* a_lanes, std::uint32_t a_count, std::uint8_t* a_rejected);
}
