#pragma once

// TreeLod: draws the tree LOD instances in the engine's place as the TreeInstances draw family. Hooks feed a mirror on the render
// thread, the depth commit uploads it to GPU tables, and TreeLodCullCS culls it in the depth segment's two phases.
// Core keeps the family's slot: its pipelines, the ownership that withholds the engine's tree LOD passes, and trees views' lists.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <cstdint>

namespace DCLF::Features::TreeLod
{
	namespace Address
	{
		inline constexpr Engine::Offset kTreeLodAtlas{ { 415172 }, { 528222 } };       // NiSourceTexture*: tree LOD's atlas
		inline constexpr Engine::Offset kDistantTreeShader{ { 415171 }, { 528221 } };  // BSDistantTreeShader*: the singleton
	}

	// The engine root a trees view's faces draw in the engine's place. One owner.
	inline constexpr Api::ViewRoot kFacesRoot = Api::ViewRoot::LodTrees;

	Api::Feature Feature();

	void InstallHooks();
	// Checks the block update's call before any hook is written. It must be a CALL, as the thunk chains.
	void PreflightHooks();

	void RegisterTables(Api::InstallContext& a_context);
	void RegisterPasses(Api::InstallContext& a_context);
	// Register after the tables, whose resources the family uses.
	void RegisterFamily(Api::InstallContext& a_context);

	/** @brief The frame constant row with the sun's ambient colour (DistantTree.hlsl's DCLFTreeSunAmbient). */
	inline constexpr std::uint32_t kSunAmbientFrameRow = 21;
	Api::DrawFamilyContribution::Faces FacesContribution();
	void RegisterFacesCull(Api::InstallContext& a_context);
	void RegisterReport(Api::InstallContext& a_context);
}
