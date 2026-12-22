// Terrain RVT bake of LOD land: blends the LAND layers (C++: LodTerrain) into a page's scratch tile, encoded
// as loaded land bakes it (TerrainVT::EncodeAlbedo). Albedo alpha is coverage: 0 where no LAND data is loaded.
// LodTerrainData: ExtendedMaterialsLodTerrain.hlsli. LodTerrainPalette (t28): slice 2p diffuse, 2p + 1 normal (gloss in alpha) of palette entry p.
// Texel rows grow with world y. Targets as TerrainVTBakePS: a texel with a TruePBR layer (LodTerrainPbr) is encoded as
// TruePBR land bakes, else as legacy land with RMAOS defaults.

#define EM_LOD_TERRAIN_TILE_UNITS 128.0
// Palette texels per layer UV tile.
#define EM_LOD_TERRAIN_PALETTE_TEXELS 256.0
#define EM_VT_BAKE_TILE 144.0

// Dual-target (Common/OrgResources.hlsli). The graph build (C++: ORGTerrainVT) draws every page of a frame into one row of
// tiles: each page's draw reads its tile's world rectangle and its pixel origin in the row from its own latch region.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

struct LodBakePage
{
	float4 Rect;    // xy: world minimum of the tile (border included), zw: its world size
	float4 Origin;  // xy: the tile's first pixel in the row
};

#define LOD_BAKE_RESOURCES(X)                                        \
	X(SHARED, ConstantBuffer, Shared, 0)                             \
	X(SRV, Texture2DArray<float4>, LodTerrainPalette, 28)            \
	X(SAMPLER, SamplerState, BakeSampler, 0)                         \
	X(LATCH, LodBakePage, Page, 1)                                   \
	X(EXTERN, Texture2D<uint4>, LodTerrainData, 27)                  \
	X(EXTERN, StructuredBuffer<float4>, LodTerrainConstants, 33)
// Header resources this shader never reads.
#define LOD_BAKE_UNREAD(X)                                     \
	X(UNREAD, Texture2DArray<uint>, TerrainVTPageTable, 23)    \
	X(UNREAD, Texture2DArray<float4>, TerrainVTPool, 32)       \
	X(UNREAD, Texture2D<float4>, TerrainVTAlbedo, 57)      \
	X(UNREAD, Texture2D<float>, TerrainVTHeight, 68)       \
	X(UNREAD, SamplerState, TerrainVTSampler, 7)               \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_PUSH_BLOCK(LOD_BAKE_RESOURCES(ORG_HANDLE))
LOD_BAKE_UNREAD(ORG_RESOURCE)

#if defined(CS_ORG_BINDLESS)
#	define LodBakeRect Page.Rect
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/Random.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainBlend.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"

#if defined(TERRAIN_VARIATION)
#	include "TerrainVariation/TerrainVariation.hlsli"
// Lattice cells per layer UV tile: the loaded landscape's WORLD_SCALE over its 96 UV tiles per lattice unit.
#	define EM_LOD_TERRAIN_VARIATION_SCALE (WORLD_SCALE / 96.0)
#endif

LOD_BAKE_RESOURCES(ORG_RESOURCE)

struct VSOut
{
	float4 position: SV_Position;
};

VSOut FullscreenVS(uint id : SV_VertexID)
{
	VSOut o;
	const float2 uv = float2((id << 1) & 2, id & 2);
	o.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

void Accumulate(uint2 texel, float f, inout float4 w03, inout float2 w45, inout float3 color)
{
	w03 += f * float4(texel.x & 0xFF, (texel.x >> 8) & 0xFF, (texel.x >> 16) & 0xFF, texel.x >> 24);
	w45 += f * float2(texel.y & 0xFF, (texel.y >> 8) & 0xFF);
	const uint c = texel.y >> 16;
	color += f * float3((c >> 11) / 31.0, ((c >> 5) & 63) / 63.0, (c & 31) / 31.0);
}

struct PSOut
{
	float4 albedo: SV_Target0;
	float4 normal: SV_Target1;
	float4 rmaos: SV_Target2;
	float4 height: SV_Target3;
};

/// A palette entry's diffuse as its texture samples on loaded land: the palette holds a TruePBR diffuse display-encoded.
float4 SamplePaletteDiffuse(float2 uv, uint slice, float lod, bool pbr)
{
	const float4 texel = LodTerrainPalette.SampleLevel(BakeSampler, float3(uv, slice * 2), lod);
	return pbr ? float4(TerrainVT::DecodeAlbedo(texel.rgb), texel.a) : texel;
}

PSOut TerrainVTLodBakePS(VSOut input)
{
	PSOut o;
	o.albedo = float4(0, 0, 0, 0);
	o.normal = float4(0.5, 0.5, 1, 0);
	o.rmaos = float4(1, 0, 1, 0.04);
	o.height = TerrainVT::EncodeHeight(0.0);

#if defined(CS_ORG_BINDLESS)
	const float2 tilePixel = input.position.xy - Page.Origin.xy;
#else
	const float2 tilePixel = input.position.xy;
#endif
	const float2 worldXY = LodBakeRect.xy + tilePixel / EM_VT_BAKE_TILE * LodBakeRect.zw;
	const float2 local = worldXY - LodTerrainWindow.xy;
	// Absolute: the window corner is a whole number of UV tiles, so the wrap is the same.
	const float2 uv = float2(worldXY.x, -worldXY.y) / EM_LOD_TERRAIN_TILE_UNITS;
#if defined(TERRAIN_VARIATION)
	// Quad reads: taken before the per-texel branch.
	const StochasticOffsets variation = ComputeStochasticOffsetsScaled(uv, EM_LOD_TERRAIN_VARIATION_SCALE, input.position.xy);
#endif
	// Bake texel against the palette texel (units per palette texel = tile units / palette texels).
	const float lod = log2(max(LodBakeRect.z / EM_VT_BAKE_TILE / (EM_LOD_TERRAIN_TILE_UNITS / EM_LOD_TERRAIN_PALETTE_TEXELS), 1.0));

	const float2 cellF = local / EM_LOD_TERRAIN_CELL_UNITS;
	const int2 cell = (int2)floor(cellF);
	const int2 absCell = LodTerrainCell.xy + cell;
	const uint2 slot = (uint2)(absCell & (EM_LOD_TERRAIN_CELLS - 1));
	const float2 inCell = (cellF - cell) * 2.0;
	const uint2 q = min((uint2)inCell, 1u);
	const uint2 quadTexel = uint2((slot.x * 2 + q.x) * 2, EM_LOD_TERRAIN_CELLS * 34 + slot.y * 2 + q.y);
	const uint key = (uint(absCell.x) & 0xFFFF) | (uint(absCell.y) << 16);
	[branch] if (LodTerrainWindow.z != 0.0 && all(cell >= 0) && all(cell < EM_LOD_TERRAIN_CELLS) && LodTerrainData.Load(int3(quadTexel + uint2(1, 0), 0)).x == key)
	{
		const uint2 slices = LodTerrainData.Load(int3(quadTexel, 0)).xy;

		const float2 grid = (inCell - q) * 16.0;
		const uint2 v0 = min((uint2)grid, 15u);
		const float2 f = grid - v0;
		const int2 base = int2(slot * 34 + q * 17 + v0);
		float4 w03 = 0;
		float2 w45 = 0;
		float3 vertexColor = 0;
		Accumulate(LodTerrainData.Load(int3(base, 0)).xy, (1 - f.x) * (1 - f.y), w03, w45, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(1, 0), 0)).xy, f.x * (1 - f.y), w03, w45, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(0, 1), 0)).xy, (1 - f.x) * f.y, w03, w45, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(1, 1), 0)).xy, f.x * f.y, w03, w45, vertexColor);

		// As loaded terrain's height blend (LandscapeHeightWeights, SharpenTerrainWeights): broken-up, smoothstepped
		// weights sharpened by each layer's height, the diffuse alpha (its legacy height source).
		const bool heightBlend = LodTerrainWindow.w != 0.0;
		[branch] if (heightBlend)
		{
			const float sum = dot(w03, 1.0) + w45.x + w45.y;
			w03 /= max(sum, 1e-6);
			w45 /= max(sum, 1e-6);
			BreakUpTerrainWeights(worldXY, w03, w45);
			w03 = smoothstep(0, 1, w03);
			w45 = smoothstep(0, 1, w45);
		}
		float weights[6] = { w03.x, w03.y, w03.z, w03.w, w45.x, w45.y };
		float4 diffuse[6], normals[6], rmaosLayers[6];
		float specPowers[6];
		bool pbrLayers[6];
		float logMax = -1e30;
		[unroll] for (uint layer = 0; layer < 6; layer++)
		{
			diffuse[layer] = 0;
			normals[layer] = 0;
			rmaosLayers[layer] = 0;
			specPowers[layer] = 0;
			pbrLayers[layer] = false;
			const uint slice = ((layer < 4 ? slices.x : slices.y) >> ((layer & 3) * 8)) & 0xFF;
			[branch] if (weights[layer] > (heightBlend ? 1e-3 : 0.5) && slice != 0xFF)
			{
				// As loaded TruePBR land: a TruePBR set's RMAOS, two-channel normal; a legacy set beside one gets
				// roughness 1 - gloss and no specular.
				rmaosLayers[layer] = LodTerrainPbrOf(slice);
				pbrLayers[layer] = any(rmaosLayers[layer] != 0.0);
				// Each tap converts to working space before the blend, as loaded land's do.
#if defined(TERRAIN_VARIATION)
				const float2 uv1 = frac(uv + variation.offset1);
				const float2 uv2 = frac(uv + variation.offset2);
				diffuse[layer] = StochasticBlendColorTaps(SamplePaletteDiffuse(uv1, slice, lod, pbrLayers[layer]), SamplePaletteDiffuse(uv2, slice, lod, pbrLayers[layer]), variation, true, pbrLayers[layer]);
				normals[layer] = StochasticBlendColorTaps(LodTerrainPalette.SampleLevel(BakeSampler, float3(uv1, slice * 2 + 1), lod), LodTerrainPalette.SampleLevel(BakeSampler, float3(uv2, slice * 2 + 1), lod), variation);
#else
				diffuse[layer] = ColorManagement::DiffuseToWorking(SamplePaletteDiffuse(frac(uv), slice, lod, pbrLayers[layer]), pbrLayers[layer]);
				normals[layer] = LodTerrainPalette.SampleLevel(BakeSampler, float3(frac(uv), slice * 2 + 1), lod);
#endif
				specPowers[layer] = LodTerrainSpecPowerOf(slice);
				if (pbrLayers[layer]) {
					const float2 xy = normals[layer].xy * 2.0 - 1.0;
					normals[layer].z = sqrt(saturate(1.0 - dot(xy, xy))) * 0.5 + 0.5;
				} else {
					rmaosLayers[layer] = float4(1.0 - normals[layer].w, 0.0, 1.0, 0.0);
				}
				if (heightBlend) {
					// log2 of pow(w * hb^(HEIGHT_MULT * h), hb), hb = 1 + HEIGHT_POWER
					weights[layer] = (1 + HEIGHT_POWER) * (log2(weights[layer]) + HEIGHT_MULT * diffuse[layer].a * log2(1 + HEIGHT_POWER));
					logMax = max(logMax, weights[layer]);
				}
			}
			else
			{
				weights[layer] = heightBlend ? -1e30 : 0.0;
			}
		}
		float3 blended = 0;
		float4 normalGloss = 0;
		float specPower = 0;
		float4 rmaos = 0;
		bool pbr = false;
		float height = 0;
		float total = 0;
		[unroll] for (uint k = 0; k < 6; k++)
		{
			// A rejected layer (-1e30) stays out even when every layer is rejected and logMax is -1e30 too.
			const float w = heightBlend ? (weights[k] > -1e29 ? exp2(weights[k] - logMax) : 0.0) : weights[k];
			blended += diffuse[k].rgb * w;
			normalGloss += normals[k] * w;
			specPower += specPowers[k] * w;
			rmaos += rmaosLayers[k] * w;
			pbr = pbr || (pbrLayers[k] && w > 0.0);
			height += (diffuse[k].a - 0.5) * w;
			total += w;
		}
		[branch] if (total > 0.0)
		{
			// As loaded terrain: tinted by the vertex colour normalized by its largest channel.
			float3 albedo = blended / total;
			if (!SharedData::lodBlendingSettings.DisableTerrainVertexColors)
				albedo *= ColorManagement::SRGBToWorking(vertexColor / max(max(max(vertexColor.x, vertexColor.y), vertexColor.z), 1e-6));
			o.albedo = float4(TerrainVT::EncodeAlbedo(albedo), 1);
			// The layers' heights at HeightScale 1, as the loaded bake stores them (LandscapeHeightWeights).
			o.height = TerrainVT::EncodeHeight(height / total);
			// Toksvig, as TerrainVTBakePS: the averaged normal's shortening widens the highlight.
			normalGloss /= total;
			specPower /= total;
			const float normalLength = clamp(length(normalGloss.xyz * 2.0 - 1.0), 0.05, 1.0);
			[branch] if (pbr)
			{
				// Toksvig on the roughness, as TerrainVTBakePS bakes TruePBR land.
				rmaos /= total;
				const float alpha = rmaos.x * rmaos.x;
				rmaos.x = sqrt(sqrt(alpha * alpha + rcp(normalLength) - 1.0));
				o.normal = float4(normalGloss.xy, 0.0, saturate(normalGloss.w));
				o.rmaos = saturate(rmaos);
			}
			else
			{
				const float toksvig = normalLength / lerp(specPower, 1.0, normalLength);
				o.normal = float4(normalGloss.xy, TerrainVT::EncodeSpecPower(toksvig * specPower), normalGloss.w * (1.0 + toksvig * specPower) / (1.0 + specPower));
			}
		}
	}
	return o;
}
