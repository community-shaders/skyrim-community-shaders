#pragma once

// Particle shader geometry as DCLF scene objects (dclf-architecture.md, "Particles"). A shader effect's glow on an actor, such as
// Detect Life's or a fire hit's, is a BSParticleShaderGeometry (geometry type 11) with a BSParticleShaderProperty under the
// engine's particle shader root. Rain and snow (the property with an emitter) stay with the precipitation family.
// - ParticleShaderFeature.cpp: the switch, ObjectClass::ParticleShader and its category root.
// - ParticleShaderCensus.cpp: the root's tracked geometry and Core's verdicts, and the report line.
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

	/** @brief Whether the feature is on (CS_DCLF_PARTICLE_SHADER=1). Read at install. */
	bool Enabled();

	/** @brief The root the render thread listed last, as a key. Never dereferenced. */
	const void* ListedRoot();

	void RegisterCensus(Api::InstallContext& a_context);
}
