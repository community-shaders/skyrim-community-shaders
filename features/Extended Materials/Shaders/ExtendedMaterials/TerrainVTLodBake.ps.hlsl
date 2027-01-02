// Terrain RVT bake of LOD land: blends the LAND layers (C++: LodTerrain) into a page's scratch tile, encoded
// as loaded land bakes it (TerrainVT::EncodeAlbedo). Albedo alpha is coverage: 0 where no LAND data is loaded.
// LodTerrainData: ExtendedMaterialsLodTerrain.hlsli. LodTerrainPalette (t28): slice 2p diffuse, 2p + 1 normal (gloss in alpha) of palette entry p.
// Texel rows grow with world y. Targets as TerrainVTBakePS: a texel of a cell with a TruePBR layer (ReadQuad) is encoded as
// TruePBR land bakes, else as legacy land with RMAOS defaults.

// World units per layer UV tile of loaded land (fLandTextureTilingMult = 3, its default).
#define EM_LOD_TERRAIN_TILE_UNITS (512.0 / 3.0)
// Palette texels per layer UV tile.
#define EM_LOD_TERRAIN_PALETTE_TEXELS 256.0
#define EM_VT_BAKE_TILE 144.0

// The pass (C++: TerrainVTPasses) draws every page of a frame into one row of tiles, a quad per page. The latch holds a LodBakePage
// for each instance.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

struct LodBakePage
{
	float4 Rect;    // xy: world minimum of the tile (border included), zw: its world size
	float4 Origin;  // xy: the tile's first pixel in the row, zw: the row's size in pixels
};

#define LOD_BAKE_RESOURCES(X)                             \
	X(SHARED, ConstantBuffer, Shared, 0)                  \
	X(SRV, Texture2DArray<float4>, LodTerrainPalette, 28) \
	X(SAMPLER, SamplerState, BakeSampler, 0)              \
	X(LATCH, LodBakePage, FirstPage, 1)                   \
	X(EXTERN, Texture2D<uint4>, LodTerrainData, 27)       \
	X(EXTERN, StructuredBuffer<float4>, LodTerrainConstants, 33)
// Header resources this shader never reads.
#define LOD_BAKE_UNREAD(X)                                  \
	X(UNREAD, Texture2DArray<uint>, TerrainVTPageTable, 23) \
	X(UNREAD, Texture2DArray<float4>, TerrainVTPool, 32)    \
	X(UNREAD, Texture2D<float4>, TerrainVTAlbedo, 57)       \
	X(UNREAD, Texture2D<float>, TerrainVTHeight, 68)        \
	X(UNREAD, SamplerState, TerrainVTSampler, 7)            \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)
ORG_PUSH_BLOCK(LOD_BAKE_RESOURCES(ORG_HANDLE))
LOD_BAKE_UNREAD(ORG_RESOURCE)

#include "Common/ColorManagement.hlsli"
#include "Common/Random.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsLodTerrain.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainBlend.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"

#if defined(TERRAIN_VARIATION)
#	include "TerrainVariation/TerrainVariation.hlsli"
#endif

LOD_BAKE_RESOURCES(ORG_RESOURCE)

struct VSOut
{
	float4 position: SV_Position;
	nointerpolation float4 rect: RECT;      // LodBakePage's
	nointerpolation float2 origin: ORIGIN;  // LodBakePage's xy
};

VSOut TerrainVTLodBakeVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	const LodBakePage page = OrgLatch_FirstPage.Load<LodBakePage>(OrgOffset_FirstPage + instance * 32);
	// Two triangles: (0,0) (1,0) (0,1), then (0,1) (1,0) (1,1).
	const uint corner = vertex < 3 ? vertex : vertex - 2;
	const float2 at = (page.Origin.xy + float2(corner & 1, corner >> 1) * EM_VT_BAKE_TILE) / page.Origin.zw;
	VSOut o;
	o.position = float4(at * float2(2, -2) + float2(-1, 1), 0, 1);
	o.rect = page.Rect;
	o.origin = page.Origin.xy;
	return o;
}

void Accumulate(uint2 texel, float f, inout float weights[6], inout float3 color)
{
	[unroll] for (uint i = 0; i < 6; i++)
		weights[i] += f * (((i < 4 ? texel.x : texel.y) >> ((i & 3) * 8)) & 0xFF);
	const uint c = texel.y >> 16;
	color += f * float3((c >> 11) / 31.0, ((c >> 5) & 63) / 63.0, (c & 31) / 31.0);
}

// Vertices over which quads blend into each other at their border, as LandscapeSeamsFix::BlendRadius.
#define EM_LOD_TERRAIN_SEAM_VERTICES 3.0
// Entries a texel blends: six layers of its own quad and of the three that meet it at a corner.
#define EM_LOD_TERRAIN_BLEND_LAYERS 24

/// Reads absolute quad `quad`'s layers at vertex position `grid` (0-16), weights summing to `share`; false when its cell is not loaded.
/// `pbr`: the cell has a TruePBR layer, so loaded land shades all of it as TruePBR (TruePBR::IsPBRLand).
bool ReadQuad(int2 quad, float2 grid, float share, out uint slices[6], out float weights[6], out float3 vertexColor, out bool pbr)
{
	vertexColor = 0;
	[unroll] for (uint n = 0; n < 6; n++)
	{
		slices[n] = 0xFF;
		weights[n] = 0;
	}
	const uint2 v0 = min((uint2)grid, 15u);
	const float2 f = grid - v0;
	int2 base;
	uint2 packed;
	const bool found = LodTerrainQuad(quad, v0, base, packed);
	pbr = (packed.y >> 16) != 0;
	[branch] if (found && share > 0.0)
	{
		Accumulate(LodTerrainData.Load(int3(base, 0)).xy, (1 - f.x) * (1 - f.y), weights, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(1, 0), 0)).xy, f.x * (1 - f.y), weights, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(0, 1), 0)).xy, (1 - f.x) * f.y, weights, vertexColor);
		Accumulate(LodTerrainData.Load(int3(base + int2(1, 1), 0)).xy, f.x * f.y, weights, vertexColor);
		float total = 0;
		[unroll] for (uint layer = 0; layer < 6; layer++)
		{
			slices[layer] = ((layer < 4 ? packed.x : packed.y) >> ((layer & 3) * 8)) & 0xFF;
			// A layer without a palette slice leaves its weight to the quad's others.
			weights[layer] = slices[layer] != 0xFF ? weights[layer] : 0.0;
			total += weights[layer];
		}
		[unroll] for (uint i = 0; i < 6; i++)
			weights[i] *= share / max(total, 1e-6);
	}
	return found;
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

	const float2 tilePixel = input.position.xy - input.origin;
	const float2 worldXY = input.rect.xy + tilePixel / EM_VT_BAKE_TILE * input.rect.zw;
	const float2 local = worldXY - LodTerrainWindow.xy;
	// Absolute: the window corner is a whole number of UV tiles, so the wrap is the same.
	const float2 uv = worldXY / EM_LOD_TERRAIN_TILE_UNITS;
#if defined(TERRAIN_VARIATION)
	// Quad reads: taken before the per-texel branch.
	const StochasticOffsets variation = ComputeStochasticOffsets(worldXY, input.position.xy);
#endif
	// Bake texel against the palette texel (units per palette texel = tile units / palette texels).
	const float lod = max(log2(input.rect.z / EM_VT_BAKE_TILE / (EM_LOD_TERRAIN_TILE_UNITS / EM_LOD_TERRAIN_PALETTE_TEXELS)) + TerrainVT::BakeMipBias, 0.0);

	const float2 quadF = local / EM_LOD_TERRAIN_QUAD_UNITS;
	const int2 quad = LodTerrainCell.xy * 2 + (int2)floor(quadF);
	const float2 grid = frac(quadF) * 16.0;
	// Near a border the neighbour's border weights fade in up to half, so both quads reach the same blend there.
	const bool2 low = grid < 8.0;
	const float2 across = 0.5 * (1.0 - smoothstep(0.0, EM_LOD_TERRAIN_SEAM_VERTICES, min(grid, 16.0 - grid)));
	const int2 side = 1 - 2 * int2(low);
	const float2 border = 16.0 * float2(low);
	const int2 quads[4] = { quad, quad + int2(side.x, 0), quad + int2(0, side.y), quad + side };
	const float2 grids[4] = { grid, float2(border.x, grid.y), float2(grid.x, border.y), border };
	const float shares[4] = { (1 - across.x) * (1 - across.y), across.x * (1 - across.y), (1 - across.x) * across.y, across.x * across.y };
	// How close the texel is to meeting each quad: 1 at the shared border or corner, and in its own quad.
	const float reach[4] = { 1, 2 * across.x, 2 * across.y, 4 * across.x * across.y };
	uint slices[EM_LOD_TERRAIN_BLEND_LAYERS];
	float weights[EM_LOD_TERRAIN_BLEND_LAYERS];
	float3 vertexColor = 0;
	bool loaded = false;
	bool pbr = false;
	float legacyReach = 0;
	float legacyShare = 0;
	float pbrShare = 0;
	float share = 0;
	[unroll] for (uint n = 0; n < 4; n++)
	{
		uint quadSlices[6];
		float quadWeights[6];
		float3 quadColor;
		bool quadPbr;
		const bool found = ReadQuad(quads[n], grids[n], shares[n], quadSlices, quadWeights, quadColor, quadPbr);
		if (n == 0) {
			loaded = found;
			vertexColor = quadColor;
			pbr = quadPbr;
		}
		const bool legacy = found && !quadPbr;
		legacyReach = max(legacyReach, legacy ? reach[n] : 0.0);
		[unroll] for (uint i = 0; i < 6; i++)
		{
			slices[n * 6 + i] = quadSlices[i];
			weights[n * 6 + i] = quadWeights[i];
			share += quadWeights[i];
			legacyShare += legacy ? quadWeights[i] : 0.0;
			pbrShare += quadWeights[i] > 0.0 && any(LodTerrainPbrOf(quadSlices[i] & 127) != 0.0) ? quadWeights[i] : 0.0;
		}
	}
	// Legacy land cannot draw a TruePBR layer, so that layer fades out toward it and the others take over what it
	// loses (LandscapeSeamsFix::Heal). The legacy quads' share has already diluted it by the denominator.
	[branch] if (legacyReach > 0.0 && pbrShare > 0.0)
	{
		const float fade = saturate((1.0 - legacyReach) / max(1.0 - legacyShare / share, 1e-6));
		const float others = share - pbrShare;
		const float gain = others > 1e-6 ? (share - pbrShare * fade) / others : 1.0;
		[unroll] for (uint s = 0; s < EM_LOD_TERRAIN_BLEND_LAYERS; s++)
			weights[s] *= weights[s] > 0.0 && any(LodTerrainPbrOf(slices[s] & 127) != 0.0) ? fade : gain;
		share = pbrShare * fade + others * gain;
	}
	[branch] if (loaded)
	{
		// As loaded terrain's height blend (LandscapeHeightWeights, SharpenTerrainWeights): smoothstepped weights
		// sharpened by each layer's height, the diffuse alpha (its legacy height source).
		const bool heightBlend = LodTerrainWindow.w != 0.0;
		float3 blended = 0;
		float4 normalGloss = 0;
		float specPower = 0;
		float4 rmaos = 0;
		float height = 0;
		float total = 0;
		[loop] for (uint k = 0; k < EM_LOD_TERRAIN_BLEND_LAYERS; k++)
		{
			// Away from a border the neighbours' entries are all zero, and the merge below is the bake's main cost.
			[branch] if (weights[k] <= 0.0) continue;
			// Quads hold the same texture at different indices: its first weighted entry takes the weight of all.
			const uint slice = slices[k];
			float w = 0;
			bool first = true;
			[unroll] for (uint e = 0; e < EM_LOD_TERRAIN_BLEND_LAYERS; e++)
			{
				const bool same = slices[e] == slice;
				w += same ? weights[e] : 0.0;
				first = first && !(same && e < k && weights[e] > 0.0);
			}
			w = first ? w / max(share, 1e-6) : 0.0;
			if (heightBlend)
				w = smoothstep(0, 1, w);
			// Sharpened, any weight can lead once divided by the total, so a cutoff would show as a step.
			[branch] if (w > 0.0)
			{
				// As loaded TruePBR land: a TruePBR set's RMAOS, two-channel normal; a legacy set beside one gets
				// roughness 1 - gloss and no specular.
				float4 layerRmaos = LodTerrainPbrOf(slice);
				const bool layerPbr = any(layerRmaos != 0.0);
				// Each tap converts to working space before the blend, as loaded land's do.
#if defined(TERRAIN_VARIATION)
				const float2 uv1 = frac(uv + variation.offset1);
				const float2 uv2 = frac(uv + variation.offset2);
				const float4 diffuse = StochasticBlendColorTaps(SamplePaletteDiffuse(uv1, slice, lod, layerPbr), SamplePaletteDiffuse(uv2, slice, lod, layerPbr), variation, true, layerPbr);
				float4 normal = StochasticBlendColorTaps(LodTerrainPalette.SampleLevel(BakeSampler, float3(uv1, slice * 2 + 1), lod), LodTerrainPalette.SampleLevel(BakeSampler, float3(uv2, slice * 2 + 1), lod), variation);
#else
				const float4 diffuse = ColorManagement::DiffuseToWorking(SamplePaletteDiffuse(frac(uv), slice, lod, layerPbr), layerPbr);
				float4 normal = LodTerrainPalette.SampleLevel(BakeSampler, float3(frac(uv), slice * 2 + 1), lod);
#endif
				if (layerPbr) {
					const float2 xy = normal.xy * 2.0 - 1.0;
					normal.z = sqrt(saturate(1.0 - dot(xy, xy))) * 0.5 + 0.5;
				} else {
					layerRmaos = float4(1.0 - normal.w, 0.0, 1.0, 0.0);
				}
				// pow(w * hb^(HEIGHT_MULT * h), hb), hb = 1 + HEIGHT_POWER: at most hb^(HEIGHT_MULT * hb), about 3e11.
				if (heightBlend)
					w = exp2((1 + HEIGHT_POWER) * (log2(w) + HEIGHT_MULT * diffuse.a * log2(1 + HEIGHT_POWER)));
				blended += diffuse.rgb * w;
				normalGloss += normal * w;
				specPower += LodTerrainSpecPowerOf(slice) * w;
				rmaos += layerRmaos * w;
				height += (diffuse.a - 0.5) * w;
				total += w;
			}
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
