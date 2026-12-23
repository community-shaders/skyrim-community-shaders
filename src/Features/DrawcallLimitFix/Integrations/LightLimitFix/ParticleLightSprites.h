#pragma once

// Light Limit Fix's particle lights: the effect sprites that give one, and their values as of each sampling job's scene table.
// An effect gives a light when its source texture has a config (Data\ParticleLights) and it is a soft, depth tested, additive sprite
// right under an NiBillboardNode. The effect's property record says whether the texture has one (kEffectParticleLight), and a
// coordinator component lists the sprites in the scene. For each table the main thread cuts, the lane that makes it copies
// the sprites' values out of it into one block, which the render thread reads. No reader touches engine memory.
// The component also keeps the sprites whose config culls them out of the drawn set, while they stay residents and keep their light.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Integrations::LightLimitFix::ParticleSprites
{
	/**
	 * @brief The mean of a sprite's vertex colours, weighted by their alpha, taken of the encoded and of the linear colours, so it does not
	 * depend on Linear Lighting's settings. White without vertex colours.
	 */
	struct VertexTint
	{
		std::array<float, 3> encoded{ 1.0f, 1.0f, 1.0f };
		std::array<float, 3> linear{ 1.0f, 1.0f, 1.0f };
		float alpha = 1.0f;    // the highest vertex alpha
		bool tinted = false;  // it has vertex colours
		bool operator==(const VertexTint&) const = default;
	};

	/** @brief One sprite's values, as its writers left them. */
	struct Light
	{
		const void* geometry = nullptr;  // a key, never followed
		std::uint8_t clock = 0;          // the presentation clock its writers follow (Simulation::Publication::Clock)
		// Its world position. With a turn, the outermost billboard's, from which the turn places it for the drawn camera.
		std::array<float, 3> position{};
		float radius = 0.0f;                // the world bound's. With a turn, the turn gives it
		PlacementRows::Turn turn;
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

	/** @brief The integration's install. */
	void Install(Api::InstallContext& a_context);

	/** @brief Any thread, never waits: the newest complete block, or null before the first. */
	std::shared_ptr<const Block> Newest();
}
