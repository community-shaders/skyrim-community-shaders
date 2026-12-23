#ifndef __LANDSCAPE_SEAMS_HLSLI__
#define __LANDSCAPE_SEAMS_HLSLI__

#include "Common/Permutation.hlsli"

// Borrowed layers blend color, normal and material only; parallax height stays on the engine's six layers.
// Seams are a runtime branch rather than a permutation: every landscape pixel shader carries this code and
// runs it only on draws whose pass set the seams descriptor bit, which halves the landscape pixel shaders
// to compile. Every use is gated on IsActive(), so other draws take the same arithmetic as without seams.
namespace LandscapeSeams
{
	struct QuadData
	{
		float2 Origin;
		uint Flags;
		uint ExtraCount;
		float2 IsSnow;
		float2 SpecPower;
		float4 PBRParams[2];
		float4 GlintParams[2];
	};

	static const uint FlagPbr = 1u << 0;
	static const uint FlagGlint = 1u << 8;
	static const uint FlagValid = 1u << 31;

	static const float QuadSize = 2048.0;
	static const float GridCells = 16.0;

#if defined(DCLF_BINDLESS_DRAW)
	// Drawcall Limit Fix's quad table (Features/Landscape/LandscapeSeams.cpp), a frame binding. The shading row's slot 1 names the
	// quad's row. Row 0 is all zero.
	StructuredBuffer<QuadData> DCLFSeamQuads : register(t39);

	uint Descriptor(uint index)
	{
		return DCLFShading[DCLFObjectIndex].LandscapeSeamsTextures[index >> 2][index & 3];
	}
	// A heap index that stays in the heap on a row with no seam data (zero). A compiler may load a descriptor before the branch that
	// guards its use, and 0xFFFFFFFF reads past the heap: a GPU page fault on AMD.
	uint HeapIndex(uint index)
	{
		return max(Descriptor(index), 1u) - 1u;
	}
	// A pulled build's waves can hold lanes of several quads' draws, so its indices are marked as the material row's are.
#	if defined(DCLF_PULLED)
#		define DCLF_SEAM_INDEX(a_index) DCLF_ROW_INDEX(a_index)
#	else
#		define DCLF_SEAM_INDEX(a_index) (a_index)
#	endif
	Texture2D<float4> Borrowed(uint layer, uint texture)
	{
		return ResourceDescriptorHeap[DCLF_SEAM_INDEX(HeapIndex(2 + layer * 3 + texture))];
	}

	/**
	 * @brief True when this draw's quad has seam data: its shading row names the weights and the quad's row. One DCLF pipeline draws
	 * seamed and plain quads alike, so its descriptors cannot say which a draw is.
	 */
	bool IsActive()
	{
		return min(Descriptor(0), Descriptor(1)) != 0u;
	}
#elif defined(LIGHTING_ORG)
	/** @brief Never: the ORG menu scenes' Lighting build (the local map's land) binds none of the seam resources. */
	bool IsActive()
	{
		return false;
	}
#else
	/** @brief True when this draw's pass carries the seams descriptor bit (LandscapeSeamsFix sets it on blended quads). */
	bool IsActive()
	{
		return (Permutation::PixelShaderDescriptor & Permutation::LightingFlags::LandscapeSeams) != 0;
	}
#endif

#if !defined(DCLF_BINDLESS_DRAW)
	Texture2DArray<float4> Weights : register(t117);
	StructuredBuffer<QuadData> Quad : register(t118);

	Texture2D<float4> Color0 : register(t119);
	Texture2D<float4> Normal0 : register(t120);
	Texture2D<float4> Rmaos0 : register(t121);

	Texture2D<float4> Color1 : register(t122);
	Texture2D<float4> Normal1 : register(t123);
	Texture2D<float4> Rmaos1 : register(t124);
#endif

	static QuadData Data;
	static float2 ExtraWeights = 0;

	bool HasFlag(uint flag, uint layer)
	{
		return (Data.Flags & (flag << layer)) != 0;
	}

	float4 FetchSlice(int2 cell, float2 blend, int slice)
	{
#if defined(DCLF_BINDLESS_DRAW)
		Texture2DArray<float4> Weights = ResourceDescriptorHeap[DCLF_SEAM_INDEX(HeapIndex(0))];
#endif
		float4 w00 = Weights.Load(int4(cell, slice, 0));
		float4 w10 = Weights.Load(int4(cell + int2(1, 0), slice, 0));
		float4 w01 = Weights.Load(int4(cell + int2(0, 1), slice, 0));
		float4 w11 = Weights.Load(int4(cell + int2(1, 1), slice, 0));
		return lerp(lerp(w00, w10, blend.x), lerp(w01, w11, blend.x), blend.y);
	}

	void Load(float2 worldXY, inout float4 weights1, inout float4 weights2)
	{
		ExtraWeights = 0;
#if defined(DCLF_BINDLESS_DRAW)
		Data = (QuadData)0;
		if (min(Descriptor(0), Descriptor(1)) == 0u)
			return;
		Data = DCLFSeamQuads[Descriptor(1)];
#else
		Data = Quad[0];
#endif
		[branch] if ((Data.Flags & FlagValid) != 0)
		{
			float2 grid = saturate((worldXY - Data.Origin) / QuadSize) * GridCells;
			float2 cellF = min(floor(grid), GridCells - 1.0);
			float2 blend = grid - cellF;
			int2 cell = int2(cellF);

			float4 slice0 = FetchSlice(cell, blend, 0);
			float4 slice1 = FetchSlice(cell, blend, 1);

			weights1 = slice0;
			weights2.xy = slice1.xy;
			ExtraWeights = slice1.zw;
		}
	}
}

#if defined(TRUE_PBR)
#	define LANDSCAPE_SEAMS_BLEND_EXTRA(INDEX, COLOR_TEX, NORM_TEX, RMAOS_TEX, WEIGHT)                                                                                                     \
		[branch] if ((WEIGHT) > 0.01)                                                                                                                                                      \
		{                                                                                                                                                                                  \
			float weight = WEIGHT;                                                                                                                                                         \
			float4 landColor = SampleTerrainColor(COLOR_TEX, SampColorSampler, uv, sharedOffset, LandscapeSeams::HasFlag(LandscapeSeams::FlagPbr, INDEX));                                 \
			float3 landColorRGB = landColor.rgb;                                                                                                                                           \
			[branch] if (!LandscapeSeams::HasFlag(LandscapeSeams::FlagPbr, INDEX) && !LandscapeLayers::LinearLighting)                                                                     \
			{                                                                                                                                                                              \
				landColorRGB = TransferFunctions::Gamma22ToLinear(landColorRGB / Color::PBRLightingScale);                                                                                 \
			}                                                                                                                                                                              \
			float landAlpha = landColor.a;                                                                                                                                                 \
			float4 landNormal = SampleTerrain(NORM_TEX, SampColorSampler, uv, sharedOffset);                                                                                               \
			float3 landNormalRGB = Math::ReconstructTwoChannelNormal(landNormal.rgb);                                                                                                      \
			float landNormalAlpha = landNormal.a;                                                                                                                                          \
			float4 landRMAOS;                                                                                                                                                              \
			[branch] if (LandscapeSeams::HasFlag(LandscapeSeams::FlagPbr, INDEX))                                                                                                          \
			{                                                                                                                                                                              \
				landRMAOS = SampleTerrain(RMAOS_TEX, SampColorSampler, uv, sharedOffset) * float4(LandscapeSeams::Data.PBRParams[INDEX].x, 1, 1, LandscapeSeams::Data.PBRParams[INDEX].z); \
				[branch] if (LandscapeSeams::HasFlag(LandscapeSeams::FlagGlint, INDEX))                                                                                                    \
				{                                                                                                                                                                          \
					glintParameters += weight * LandscapeSeams::Data.GlintParams[INDEX];                                                                                                   \
				}                                                                                                                                                                          \
			}                                                                                                                                                                              \
			else                                                                                                                                                                           \
			{                                                                                                                                                                              \
				landRMAOS = float4(1 - landNormalAlpha, 0, 1, 0);                                                                                                                          \
			}                                                                                                                                                                              \
			blendedRMAOS += landRMAOS * weight;                                                                                                                                            \
			blendedRGB += landColorRGB * weight;                                                                                                                                           \
			blendedAlpha += landAlpha * weight;                                                                                                                                            \
			blendedNormalRGB += landNormalRGB * weight;                                                                                                                                    \
			blendedNormalAlpha += landNormalAlpha * weight;                                                                                                                                \
		}
#else
#	define LANDSCAPE_SEAMS_BLEND_EXTRA(INDEX, COLOR_TEX, NORM_TEX, RMAOS_TEX, WEIGHT) \
		LIGHTING_LANDSCAPE_BLEND_ONE_LAYER(INDEX, COLOR_TEX, SampColorSampler, NORM_TEX, SampColorSampler, WEIGHT)
#endif

#if defined(DCLF_BINDLESS_DRAW)
#	define LANDSCAPE_SEAMS_BLEND_EXTRAS                                                                                                                               \
		LANDSCAPE_SEAMS_BLEND_EXTRA(0, LandscapeSeams::Borrowed(0, 0), LandscapeSeams::Borrowed(0, 1), LandscapeSeams::Borrowed(0, 2), LandscapeSeams::ExtraWeights.x) \
		LANDSCAPE_SEAMS_BLEND_EXTRA(1, LandscapeSeams::Borrowed(1, 0), LandscapeSeams::Borrowed(1, 1), LandscapeSeams::Borrowed(1, 2), LandscapeSeams::ExtraWeights.y)
#else
#	define LANDSCAPE_SEAMS_BLEND_EXTRAS                                                                                                        \
		LANDSCAPE_SEAMS_BLEND_EXTRA(0, LandscapeSeams::Color0, LandscapeSeams::Normal0, LandscapeSeams::Rmaos0, LandscapeSeams::ExtraWeights.x) \
		LANDSCAPE_SEAMS_BLEND_EXTRA(1, LandscapeSeams::Color1, LandscapeSeams::Normal1, LandscapeSeams::Rmaos1, LandscapeSeams::ExtraWeights.y)
#endif

#endif
