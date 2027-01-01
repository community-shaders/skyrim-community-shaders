#pragma once

// Particle shader geometry as DCLF scene objects: a shader effect's glow on an actor, such as Detect
// Life's or a fire hit's, under the engine's particle shader root. Rain and snow (the property with an emitter) stay with precipitation.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace RE
{
	class NiNode;
}

namespace DCLF::Features::ParticleShader
{
	Api::Feature Feature();

	/** @brief BSParticleShaderGeometry's. */
	inline constexpr std::uint8_t kGeometryType = 11;

	/** @brief The port's material kind. */
	inline constexpr std::uint8_t kMaterialKindParticleShader = 3;

	// BSParticleShaderProperty fields.
	inline constexpr std::uint16_t kGreyscaleToColor = 0x89;  // a byte: technique bit 0
	inline constexpr std::uint16_t kGreyscaleToAlpha = 0x8A;  // a byte: technique bit 1
	inline constexpr std::uint16_t kSourceTexture = 0x140;
	inline constexpr std::uint16_t kGreyscaleTexture = 0x148;
	inline constexpr std::uint16_t kEmitter = 0x190;  // set on rain and snow

	// PropertyRecord::feature.
	inline constexpr std::uint32_t kFeatureTechnique = 3u;  // the Particle technique, 0-3
	inline constexpr std::uint32_t kFeatureEmitter = 1u << 2;
	inline constexpr std::uint32_t kFeatureCaptured = 1u << 3;

	/** @brief Any thread where the property is alive. */
	std::uint32_t TechniqueBitsOf(const void* a_property);

	/** @brief After the object class. */
	void RegisterPort(Api::InstallContext& a_context);
	/** @brief After the port. */
	void RegisterPrograms(Api::InstallContext& a_context);
	void RegisterRows(Api::InstallContext& a_context);
}
