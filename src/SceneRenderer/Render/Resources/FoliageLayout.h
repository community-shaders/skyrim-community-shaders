#pragma once

#include <cstdint>

// The foliage visibility path's buffers (Gpu/Pipelines/FoliageVisibility.h). Must match package/Shaders/SceneRenderer/FoliageVisibility.hlsli.
namespace SceneRenderer::Draws::FoliageLayout
{
	inline constexpr std::uint32_t kNumbers = 32768;  // draws with a record
	inline constexpr std::uint32_t kRecordBytes = 136;
	inline constexpr std::uint32_t kPoseGroupVertices = 64;
	inline constexpr std::uint32_t kPoseGroups = 32768;  // the most: the tables have this many, the posed vertices what the frames want
	inline constexpr std::uint32_t kPosedBytes = 48;
	inline constexpr std::uint32_t kGroupPixels = 64;

	inline constexpr std::uint32_t kBuckets = 4096;
	inline constexpr std::uint32_t kBucketBytes = 48;
	inline constexpr std::uint32_t kBucketPoseArgs = 0;
	inline constexpr std::uint32_t kBucketLightArgs = 20;
	inline constexpr std::uint32_t kHashBytes = kBuckets * kBucketBytes + 16;
	inline constexpr std::uint32_t kLists = kHashBytes + 65536 * 4;
	inline constexpr std::uint32_t kPoses = kLists + kNumbers * 24;
	inline constexpr std::uint32_t kLights = kPoses + kPoseGroups * 4;

	/** @brief Each list's pixels fill groups, but for its last one. */
	constexpr std::uint32_t LightGroups(std::uint32_t a_width, std::uint32_t a_height) { return (a_width * a_height + kGroupPixels - 1) / kGroupPixels + kNumbers; }

	// In a Z-prepass bucket's map word: the bucket's pixel stage writes IDs. In a main bucket's map capacity: compute passes light it.
	inline constexpr std::uint32_t kZBucketFoliage = 0x20000000u;
	inline constexpr std::uint32_t kMainBucketFoliage = 0x80000000u;
}
