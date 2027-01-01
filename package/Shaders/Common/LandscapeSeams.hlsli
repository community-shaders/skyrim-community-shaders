#ifndef __LANDSCAPE_SEAMS_HLSLI__
#define __LANDSCAPE_SEAMS_HLSLI__

#include "Common/Permutation.hlsli"

// A page's texel height-blends the borrowed layers like the engine's six (EM_TERRAIN_BORROWED_LAYERS). Without pages, shading
// blends their color, normal and material by vertex weight, and its parallax height stays on the engine's six layers.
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
	static const uint FlagDisplacement = 1u << 16;
	static const uint FlagValid = 1u << 31;

	static const float QuadSize = 2048.0;
	static const float GridCells = 16.0;

#if defined(DCLF_BINDLESS)
	// LandscapeSeams.cpp's quad table: a quad is its QuadData, then the packed weights of its 17x17 vertices. The shading row's slot 1 names
	// its last element, 0 for no quad.
	StructuredBuffer<uint4> DCLFSeamQuads : register(t39);
	static const uint DataBlocks = 6;    // Mirrors Landscape::kDataBlocks
	static const uint QuadBlocks = 151;  // Mirrors Landscape::kQuadBlocks

	// A texture word holds a descriptor in its low DescriptorBits. A borrowed layer's first two hold its height map's above those (PackHeights).
	static const uint DescriptorBits = 20;  // Mirrors kDescriptorBits
	static const uint HeightBits = 10;      // Mirrors kHeightBits
	static const uint DescriptorMask = (1u << DescriptorBits) - 1u;

	uint RowWord(uint index)
	{
		return DCLFShading[DCLFObjectIndex].LandscapeSeamsTextures[index >> 2][index & 3];
	}
	uint Descriptor(uint index)
	{
		return RowWord(index) & DescriptorMask;
	}
	// Never 0xFFFFFFFF: a compiler may load a descriptor before the branch that guards its use, and past the heap that is a GPU page fault on
	// AMD.
	uint HeapIndex(uint index)
	{
		return max(Descriptor(index), 1u) - 1u;
	}
	// A pulled build's waves can hold lanes of several quads' draws.
#	if defined(DCLF_PULLED)
#		define DCLF_SEAM_INDEX(a_index) DCLF_ROW_INDEX(a_index)
#	else
#		define DCLF_SEAM_INDEX(a_index) (a_index)
#	endif
	Texture2D<float4> Borrowed(uint layer, uint texture)
	{
		return ResourceDescriptorHeap[DCLF_SEAM_INDEX(HeapIndex(2 + layer * 3 + texture))];
	}
	Texture2D<float4> ColorOf(uint layer)
	{
		return Borrowed(layer, 0);
	}
	Texture2D<float4> DisplacementOf(uint layer)
	{
		const uint word = 2 + layer * 3;
		const uint descriptor = (RowWord(word) >> DescriptorBits) | ((RowWord(word + 1) >> DescriptorBits) << HeightBits);
		const uint index = max(descriptor, 1u) - 1u;
		return ResourceDescriptorHeap[DCLF_SEAM_INDEX(index)];
	}

	/** @brief One DCLF pipeline draws seamed and plain quads alike. */
	bool IsActive()
	{
		return RowWord(1) != 0u;
	}
#else
	/** @brief Never: the menu scenes bind none of the seam resources. */
	bool IsActive()
	{
		return false;
	}
#endif

	static QuadData Data;
	static float2 ExtraWeights = 0;

	bool HasFlag(uint flag, uint layer)
	{
		return (Data.Flags & (flag << layer)) != 0;
	}

#if defined(DCLF_BINDLESS)
	QuadData FetchData(uint first)
	{
		QuadData data;
		const uint4 place = DCLFSeamQuads[first];
		data.Origin = asfloat(place.xy);
		data.Flags = place.z;
		data.ExtraCount = place.w;
		const float4 perLayer = asfloat(DCLFSeamQuads[first + 1]);
		data.IsSnow = perLayer.xy;
		data.SpecPower = perLayer.zw;
		data.PBRParams[0] = asfloat(DCLFSeamQuads[first + 2]);
		data.PBRParams[1] = asfloat(DCLFSeamQuads[first + 3]);
		data.GlintParams[0] = asfloat(DCLFSeamQuads[first + 4]);
		data.GlintParams[1] = asfloat(DCLFSeamQuads[first + 5]);
		return data;
	}

	// Two vertices a block.
	uint2 PackedWeights(uint first, uint vertex)
	{
		const uint4 block = DCLFSeamQuads[first + DataBlocks + (vertex >> 1)];
		return (vertex & 1) != 0 ? block.zw : block.xy;
	}

	float4 UnpackWeights(uint packed)
	{
		return float4((packed >> uint4(0, 8, 16, 24)) & 255u) / 255.0;
	}
#endif

	void Load(float2 worldXY, inout float4 weights1, inout float4 weights2)
	{
		ExtraWeights = 0;
		Data = (QuadData)0;
#if defined(DCLF_BINDLESS)
		const uint last = RowWord(1);
		if (last == 0u)
			return;
		const uint first = last - (QuadBlocks - 1);
		Data = FetchData(first);
		[branch] if ((Data.Flags & FlagValid) != 0)
		{
			float2 grid = saturate((worldXY - Data.Origin) / QuadSize) * GridCells;
			float2 cellF = min(floor(grid), GridCells - 1.0);
			float2 blend = grid - cellF;
			int2 cell = int2(cellF);

			const uint vertex = uint(cell.y) * 17 + uint(cell.x);
			const uint2 w00 = PackedWeights(first, vertex);
			const uint2 w10 = PackedWeights(first, vertex + 1);
			const uint2 w01 = PackedWeights(first, vertex + 17);
			const uint2 w11 = PackedWeights(first, vertex + 18);

			weights1 = lerp(lerp(UnpackWeights(w00.x), UnpackWeights(w10.x), blend.x), lerp(UnpackWeights(w01.x), UnpackWeights(w11.x), blend.x), blend.y);
			const float4 upper = lerp(lerp(UnpackWeights(w00.y), UnpackWeights(w10.y), blend.x), lerp(UnpackWeights(w01.y), UnpackWeights(w11.y), blend.x), blend.y);
			weights2.xy = upper.xy;
			ExtraWeights = upper.zw;
		}
#endif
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

#if defined(DCLF_BINDLESS)
#	define LANDSCAPE_SEAMS_BLEND_EXTRAS                                                                                                                               \
		LANDSCAPE_SEAMS_BLEND_EXTRA(0, LandscapeSeams::Borrowed(0, 0), LandscapeSeams::Borrowed(0, 1), LandscapeSeams::Borrowed(0, 2), LandscapeSeams::ExtraWeights.x) \
		LANDSCAPE_SEAMS_BLEND_EXTRA(1, LandscapeSeams::Borrowed(1, 0), LandscapeSeams::Borrowed(1, 1), LandscapeSeams::Borrowed(1, 2), LandscapeSeams::ExtraWeights.y)
#else
#	define LANDSCAPE_SEAMS_BLEND_EXTRAS
#endif

#endif
