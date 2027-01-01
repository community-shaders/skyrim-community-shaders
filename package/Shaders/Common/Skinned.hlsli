#ifndef __SKINNED_DEPENDENCY_HLSL__
#define __SKINNED_DEPENDENCY_HLSL__

#if defined(ORG_LATCHED_BONES)
// The draw's two latched palettes, by number. The including shader reads a row with OrgBoneRow(palette, row).
static const uint PreviousBones = 0;
static const uint Bones = 1;
#endif

#if defined(ORG_LATCHED_BONES) || defined(DCLF_BINDLESS) || defined(SKINNED_OBJECT_PALETTES)
namespace Skinned
{
	// A bone's three rows.
	float3x4 BoneRows(uint palette, int bone)
	{
#	if defined(DCLF_BINDLESS) || defined(SKINNED_OBJECT_PALETTES)
		// A palette is an object's rows in DCLFPalettes, from their first.
		return float3x4(DCLFPalettes[palette + bone], DCLFPalettes[palette + bone + 1], DCLFPalettes[palette + bone + 2]);
#	else
		return float3x4(OrgBoneRow(palette, bone), OrgBoneRow(palette, bone + 1), OrgBoneRow(palette, bone + 2));
#	endif
	}

	// The rows are in absolute world space, so the pivot (the drawing camera's posAdjust) comes off each bone before the blend.
	float3x4 GetBoneTransformMatrix(uint palette, int4 boneIndices, float3 pivot, float4 boneWeights)
	{
		precise float3x4 pivotMatrix = transpose(float4x3(0.0.xxx, 0.0.xxx, 0.0.xxx, pivot));
		precise float3x4 boneMatrix1 = BoneRows(palette, boneIndices.x) - pivotMatrix;
		precise float3x4 boneMatrix2 = BoneRows(palette, boneIndices.y) - pivotMatrix;
		precise float3x4 boneMatrix3 = BoneRows(palette, boneIndices.z) - pivotMatrix;
		precise float3x4 boneMatrix4 = BoneRows(palette, boneIndices.w) - pivotMatrix;
		// Named: the colour pass tests EQUAL against the prepass, and in SPIR-V a caller's `precise` does not reach in here.
		precise float3x4 blended = boneMatrix1 * boneWeights.x + boneMatrix2 * boneWeights.y + boneMatrix3 * boneWeights.z + boneMatrix4 * boneWeights.w;
		return blended;
	}

	float3x3 GetBoneRSMatrix(uint palette, int4 boneIndices, float4 boneWeights)
	{
		const float3x3 rs1 = (float3x3)BoneRows(palette, boneIndices.x), rs2 = (float3x3)BoneRows(palette, boneIndices.y),
					   rs3 = (float3x3)BoneRows(palette, boneIndices.z), rs4 = (float3x3)BoneRows(palette, boneIndices.w);
		return boneWeights.x * rs1 + boneWeights.y * rs2 + boneWeights.z * rs3 + boneWeights.w * rs4;
	}

#	if defined(DCLF_BINDLESS) || defined(SKINNED_OBJECT_PALETTES)
	// A bone index stays within the object's rows, so a vertex never reads another block's.
	int4 BoneIndicesWithin(int4 boneIndices, uint rows)
	{
		return clamp(boneIndices, 0, max(int(rows) - 3, 0));
	}

	float3x4 GetBoneTransformMatrixBindless(uint base, uint rows, int4 boneIndices, float3 pivot, float4 boneWeights)
	{
		return GetBoneTransformMatrix(base, BoneIndicesWithin(boneIndices, rows), pivot, boneWeights);
	}

	float3x3 GetBoneRSMatrixBindless(uint base, uint rows, int4 boneIndices, float4 boneWeights)
	{
		return GetBoneRSMatrix(base, BoneIndicesWithin(boneIndices, rows), boneWeights);
	}
#	endif  // DCLF_BINDLESS || SKINNED_OBJECT_PALETTES
}
#endif

#endif  // __SKINNED_DEPENDENCY_HLSL__