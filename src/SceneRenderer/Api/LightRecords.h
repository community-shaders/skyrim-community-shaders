#pragma once

namespace RE
{
	class BSLight;
}

namespace SceneRenderer::ScenePublish
{
	/**
	 * @brief A scene light's values as its writers left them. The LOD dimmer is not here: the main thread writes it once a drawn frame
	 * (BSLight::CullAndFade).
	 */
	struct LightRecord
	{
		float position[3];
		float radius;  // NiLight radius.x
		float fade;
		float diffuse[3];
		bool hidden;     // the NiLight's kHidden
		bool mainOwned;  // its reference is the player or a projectile: the main thread writes it between seals
		bool operator==(const LightRecord&) const = default;
	};

	/** @brief Main thread, for a capture. False for a light the main thread writes, which is read live, and for one CS has no record of. */
	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out);

	/** @brief Any thread, right after a writer with no event (TESObjectLIGH::GenDynamic) wrote a_niLight: its values are read again. */
	void NoteLightWritten(const void* a_niLight);
}
