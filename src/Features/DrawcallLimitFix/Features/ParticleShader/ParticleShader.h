#pragma once

// Particle shader geometry as DCLF scene objects (dclf-architecture.md, "Particles"). A shader effect's glow on an actor, such as
// Detect Life's or a fire hit's, is a BSParticleShaderGeometry (geometry type 11) with a BSParticleShaderProperty under the
// engine's particle shader root. Rain and snow (the property with an emitter) stay with the precipitation family.
// - ParticleShaderFeature.cpp: the switch, ObjectClass::ParticleShader and its category root.
// - ParticleShaderCensus.cpp: the root's tracked geometry and Core's verdicts, and the report line.
// - ParticleShaderPort.cpp: the material port, kind 3, whose snapshot is the property itself.
// - ParticleShaderPrograms.cpp: the program family, built from Particle.hlsl.
// - ParticleShaderRows.cpp: geometry type 11, its palette rows class (header and quads from the snapshots) and the frame's globals.
// Included by the feature's sources only.

#include "Features/DrawcallLimitFix/Api/Feature.h"

#include <cstdint>

namespace RE
{
	class NiNode;
}

namespace DCLF::Features::ParticleShader
{
	Api::Feature Feature();

	/** @brief BSParticleShaderGeometry's geometry type. */
	inline constexpr std::uint8_t kGeometryType = 11;

	/** @brief The port's material kind. Kinds go out in registration order: Effects 1, Water 2, then this. */
	inline constexpr std::uint8_t kMaterialKindParticleShader = 3;

	// BSParticleShaderProperty fields.
	inline constexpr std::uint16_t kGreyscaleToColor = 0x89;  // a byte: technique bit 0
	inline constexpr std::uint16_t kGreyscaleToAlpha = 0x8A;  // a byte: technique bit 1
	inline constexpr std::uint16_t kSourceTexture = 0x140;
	inline constexpr std::uint16_t kGreyscaleTexture = 0x148;
	inline constexpr std::uint16_t kEmitter = 0x190;  // set on rain and snow

	// PropertyRecord::feature as the port captures it.
	inline constexpr std::uint32_t kFeatureTechnique = 3u;  // the Particle technique, 0-3
	inline constexpr std::uint32_t kFeatureEmitter = 1u << 2;
	inline constexpr std::uint32_t kFeatureCaptured = 1u << 3;

	/** @brief The Particle technique (0-3) a live property selects. Any thread where the property is alive. */
	std::uint32_t TechniqueBitsOf(const void* a_property);

	/** @brief Whether the feature is on (unless CS_DCLF_PARTICLE_SHADER=0). Read at install. */
	bool Enabled();

	/** @brief The root the render thread listed last, as a key. Never dereferenced. */
	const void* ListedRoot();

	void RegisterCensus(Api::InstallContext& a_context);
	/** @brief The material port. After the object class. */
	void RegisterPort(Api::InstallContext& a_context);
	/** @brief The program family. After the port. */
	void RegisterPrograms(Api::InstallContext& a_context);
	/** @brief The geometry type, its palette rows class and the frame globals the rows read. */
	void RegisterRows(Api::InstallContext& a_context);
}
