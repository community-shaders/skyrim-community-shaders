#pragma once

#include "RE/N/NiMatrix3.h"
#include "RE/N/NiPoint3.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

/** @brief The lights of glow sprites, which Drawcall Limit Fix's integration finds and Light Limit Fix adds to its own. */
namespace LLFSprites
{
	/**
	 * @brief The mean of a sprite's vertex colours, weighted by alpha, of the encoded and of the linear colours, so it does not depend on
	 * Linear Lighting's settings. White without vertex colours.
	 */
	struct VertexTint
	{
		std::array<float, 3> encoded{ 1.0f, 1.0f, 1.0f };
		std::array<float, 3> linear{ 1.0f, 1.0f, 1.0f };
		float alpha = 1.0f;   // the highest vertex alpha
		bool tinted = false;  // it has vertex colours
		bool operator==(const VertexTint&) const = default;
	};

	/** @brief How a sprite under billboards turns to the camera. Only Turned knows the rows' layout. */
	using Turn = std::shared_ptr<const std::vector<std::array<float, 4>>>;

	/** @brief One sprite's values, as its writers left them. */
	struct Light
	{
		const void* geometry = nullptr;  // a key, never followed
		std::uint8_t clock = 0;          // the presentation clock its writers follow (Simulation::Publication::Clock)
		// Its world position. With a turn, the outermost billboard's, from which the turn places it for the drawn camera.
		std::array<float, 3> position{};
		float radius = 0.0f;  // the world bound's. With a turn, the turn gives it
		Turn turn;
		std::array<float, 3> baseColour{};  // the material's, encoded
		float baseScale = 0.0f;
		std::array<float, 3> emittance{ 1.0f, 1.0f, 1.0f };  // encoded
		VertexTint tint;
	};

	/** @brief Every sprite's values as of one snapshot. Immutable. */
	struct Block
	{
		std::uint64_t id = 0;           // the snapshot's
		std::array<double, 2> times{};  // its sample times by clock, as LightLimitFixLights::times
		std::vector<Light> lights;
	};

	/** @brief Any thread, never waits: the newest complete block, or null before the first. */
	std::shared_ptr<const Block> Newest();

	/** @brief A sprite's world position and radius (w) once a_turn turned it to a camera, with its outermost billboard at a_place. Render thread. */
	std::array<float, 4> Turned(const Turn& a_turn, const std::array<float, 3>& a_place, const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye);
}
