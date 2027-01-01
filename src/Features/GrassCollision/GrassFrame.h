#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "../../../package/Shaders/SceneRenderer/SharedLayout.hlsli"

// What Grass Collision hands to DCLF's grass draws. Nothing in this header includes DCLF.
namespace GrassShared
{
#include "../../../package/Shaders/Common/GrassWindLayout.hlsli"
	static_assert(sizeof(WindConstants) == 304 && offsetof(WindConstants, frontDir) == 16 && offsetof(WindConstants, gustTable) == 32 && offsetof(WindConstants, stormWave) == 288);

	struct WindFrame
	{
		WindConstants constants{};
		float stormTime[2]{};              // the storm waves' extra time, in the grass timer's units: this frame's and the previous frame's
		float direction[2]{ 0.0f, 1.0f };  // the shared wind's, with followShared
		bool followShared = false;         // false: each shape keeps the engine's direction
		float swayScale = 1.0f;            // multiplies the engine's wind strength
	};

	/** @brief The collision texture's published id (RenderGraph/PublishedResources.h). */
	inline constexpr std::string_view kCollisionGraphId = "GrassCollision::Collision";
	/** @brief Its tile mask's: a texel per 8x8 cells, above 0 where grass can still be displaced. */
	inline constexpr std::string_view kCollisionTileMaskGraphId = "GrassCollision::TileMask";

	/** @brief Where the displacement texture lies this frame. */
	struct alignas(16) CollisionConstants
	{
		float2 PosOffset;              // cell origin in camera model space
		DirectX::XMUINT2 ArrayOrigin;  // xy: array origin (clipmap wrapping)

		DirectX::XMINT2 ValidMargin;
		float TimeDelta;
		std::uint32_t BoundingBoxCount;

		float CameraHeightDelta;
		float3 pad0;
	};
	static_assert(sizeof(CollisionConstants) == 48);
}
