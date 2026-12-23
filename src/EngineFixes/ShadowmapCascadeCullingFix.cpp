// Inspired by "Shadow Fixes - SKSE" by Zzyxzz: https://www.nexusmods.com/skyrimspecialedition/mods/195345
#include "ShadowmapCascadeCullingFix.h"

#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

void ShadowmapCascadeCullingFix::Install()
{
	gfSplitOverlap = reinterpret_cast<float*>(REL::RelocationID(513805, 391863).address());

	stl::write_thunk_call<BSShadowDirectionalLight_SetFrameCamera_BuildCascadeCameraCullingPlanes>(REL::RelocationID(101499, 108496).address() + Util::VersionedRelocation::Select(0x1B12, 0x1C02, 0x1C12));
	NativeHooks::ReplacedBy<BSShadowDirectionalLight_SetFrameCamera_BuildCascadeCameraCullingPlanes>("the sun's cameras (Features/Shadows/Native/SunCamera.cpp)");
}

void ShadowmapCascadeCullingFix::BSShadowDirectionalLight_SetFrameCamera_BuildCascadeCameraCullingPlanes::thunk(RE::BSShadowDirectionalLight* dirLight, RE::NiFrustumPlanes& outPlanes, FrustumSplit& frustumSplit, uint32_t splitCornerIndices[8], uint32_t numSplitCornerIndices, RE::NiPoint3& lightDir, RE::NiPoint3& cameraPos, uint32_t cornerOffsetIndex)
{
	func(dirLight, outPlanes, frustumSplit, splitCornerIndices, numSplitCornerIndices, lightDir, cameraPos, cornerOffsetIndex);

	// This fix pulls the far face corners back towards the near face corners by double fSplitOverlap to provide an effective overlap of 1 * fSplitOverlap in each direction.
	// This corrects the vanilla behaviour which sets nearFace = farFace for the next cascade camera, where nearFace already includes +fSplitOverlap
	// which incorrectly pushes out the culling for the next cascade camera causing shadow gaps even at the default fSplitOverlap of 100.
	// This newly calculated farFace is not immediately used but will be copied into the nearFace for the next cascade camera and provide effective overlap.

	const float splitOverlap = *gfSplitOverlap * 2.0f;

	for (uint32_t i = 0; i < 4; ++i) {
		auto& nearCorner = frustumSplit.nearFace[i];
		auto& farCorner = frustumSplit.farFace[i];
		auto dir = farCorner - nearCorner;
		dir.Unitize();

		farCorner -= dir * splitOverlap;
	}
}
