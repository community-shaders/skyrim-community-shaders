#pragma once

// Grass's GPU layouts for C++. The rows, flags and limits are shared with the shaders in GrassLayout.hlsli.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/GrassCollision/GrassFrame.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Gpu/OwnedRows.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "../../../../../package/Shaders/SceneRenderer/SharedLayout.hlsli"

namespace DCLF::GrassInstances
{
#include "../../../../../features/Drawcall Limit Fix/Shaders/DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"

	static_assert(sizeof(ShapeRow) == 32 && sizeof(MeshRow) == 48 && sizeof(BucketRow) == 192 && sizeof(TextureRow) == 32 && sizeof(BucketEntry) == 288);
	static_assert(sizeof(InstanceFrame) == 12 && sizeof(InstanceLight) == 32 && sizeof(CullRow) == 76 && sizeof(WindRow) == 320 && sizeof(DrawRow) == 608);
	static_assert(sizeof(DrawsHeader) == 32 && sizeof(DrawArgs) == 24 && kDrawsBytes == 172064);
	static_assert(offsetof(BucketRow, mesh) == kBucketMesh && offsetof(BucketRow, visibleBase) == kBucketVisibleBase && offsetof(BucketRow, canopyHeight) == kBucketCanopyHeight &&
				  offsetof(BucketEntry, textures) == kBucketTextures && offsetof(InstanceFrame, light) == kFrameLight && offsetof(DrawRow, wind) + offsetof(WindConstants, gustTable) == kRowGustTable);
	static_assert(offsetof(DrawsHeader, phaseOneDraws) == kPhaseOneDraws && offsetof(DrawsHeader, phaseTwoDraws) == kPhaseTwoDraws && offsetof(DrawsHeader, colourDraws) == kColourDraws &&
				  offsetof(DrawsHeader, retests) == kRetests && offsetof(DrawsHeader, phaseOneInstances) == kPhaseOneInstances && offsetof(DrawsHeader, phaseTwoInstances) == kPhaseTwoInstances);
	// Members that DXC would move if they were not at a multiple of their size.
	static_assert(offsetof(BucketRow, boundCenter) % 16 == 0 && offsetof(BucketRow, scaleMask) % 16 == 0 && offsetof(BucketRow, pbrParams1) % 16 == 0 &&
				  offsetof(BucketRow, windDirection) % 8 == 0 && offsetof(BucketRow, pbrParams3) % 16 == 0);
	static_assert(offsetof(DrawRow, windVector) % 16 == 0 && offsetof(DrawRow, dirLightDirection) % 16 == 0 && offsetof(DrawRow, collisionOffset) % 8 == 0 &&
				  offsetof(DrawRow, light) % 8 == 0 && offsetof(DrawRow, wind) % 16 == 0 && offsetof(WindRow, stormTime) % 8 == 0);
	static_assert((kBucketNoMaps << kTiers) <= (1u << kBucketTenancyShift), "a bucket's flags and its tenancy share a word");
	static_assert((std::uint64_t(kMaxDrawSlots) << 16) <= 0x7FFFFFFFu, "the draw slot rides in a signed vertex offset");

	inline constexpr std::uint32_t kInstanceShorts = 16;

	/**
	 * @brief One engine instance record, 16 halfs: [0..2] position from the shape origin, [3] colour scale, [13] scale variance. The rotation
	 * rows are (h4, h5, h6), (h8, h9, h10) and (h12, h7, h11).
	 */
	struct Instance
	{
		std::array<std::uint16_t, kInstanceShorts> shorts{};
		bool operator==(const Instance&) const = default;
	};
	static_assert(sizeof(Instance) == kInstanceBytes);

	// It grows to what the meshes need.
	inline constexpr std::uint32_t kInitialArenaIndices = 1u << 20;
	// An R16 index names one of the mesh's vertices, or past them a copy of one, of which there are at most one a triangle.
	inline constexpr std::uint32_t kMaxMeshLeads = 1u << 16;

	/** @brief The indices, padded to a whole word, then a 32-bit word per possible lead. */
	constexpr std::uint32_t MeshArenaIndices(std::uint32_t a_indexCount, std::uint32_t a_vertexCount)
	{
		return ((a_indexCount + 1) & ~1u) + 2 * (a_vertexCount + a_indexCount / 3);
	}

	/**
	 * @brief The diffuse texel that tells complex grass (a normal map in the lower half) from plain, as RunGrass.hlsl unpacks it: 10 bits a
	 * channel, and the top bit set. A streamed texture's window has only an average of it.
	 */
	inline std::uint32_t PackLayoutTexel(const std::array<float, 4>& a_texel)
	{
		std::uint32_t packed = kPlainLayoutTexel;
		for (std::uint32_t c = 0; c < 3; ++c)
			packed |= static_cast<std::uint32_t>(std::clamp(a_texel[c], 0.0f, 1.0f) * 1023.0f + 0.5f) << (10 * c);
		return packed;
	}

	inline constexpr std::uint64_t kLightTableBytes = std::uint64_t(kLitInstances) * (sizeof(std::uint32_t) + sizeof(InstanceLight));

	// Visible entries fill the first 2 words per slot. The retest list starts at kRetestOffsetPerUnit * units bytes.
	inline constexpr std::uint32_t kVisibleUnitBytes = 12;
	inline constexpr std::uint32_t kRetestOffsetPerUnit = 8;
}
