#pragma once

// NPC faces and the dynamic shapes under any other node, such as RaceMenu's face overlays (dclf-architecture.md, "NPC faces: positions published by the engine's own writer").
// No draw reads positions from the shape itself. Hooks in the engine's morph job publish snapshots (FaceSnapshots),
// a coordinator component tracks the face shapes (FaceShapes.cpp), and a vertex stream uploads the positions (FacePositions.cpp).

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Faces
{
	Api::Feature Feature();
	// a_taken says whether the face objects are DCLF's.
	void RegisterShapes(Api::InstallContext& a_context, bool a_taken);
	// Register after the component.
	void RegisterPositions(Api::InstallContext& a_context);
}
