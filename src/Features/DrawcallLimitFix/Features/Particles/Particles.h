#pragma once

// Particles (dclf-architecture.md, "Particles"): DCLF draws NiParticleSystem geometry with a
// BSEffectShaderProperty in the forward epoch's sort, with quads built from snapshots taken at the engine's particle update,
// and BSStripParticleSystem geometry with the strips its particles trail.
// The feature registers the particle geometry types, the snapshot store and hooks (ParticleSnapshots.h), the palette rows classes
// (ParticleRows.cpp, StripRows.cpp) and its parity and report lines. Core keeps the item class, the deferral of its items in FrameValues' chunks,
// and the Effect port's particle eligibility. Included by the feature's sources only.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/Features/Particles/ParticleSnapshots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <string>

namespace DCLF::Features::Particles
{
	Api::Feature Feature();

	void RegisterReport(Api::InstallContext& a_context);

	void RegisterRows(Api::InstallContext& a_context);
	void RegisterStripRows(Api::InstallContext& a_context);
}
