// Terrain runtime virtual texture: landscape colour, normal, RMAOS and parallax height from one world-space page
// cache shared by loaded and LOD terrain (C++: TerrainVT). Mip m texel = EM_VT_TEXEL0 * 2^m absolute world units.
// TerrainVTPageTable (t23), 64 x 64 x mips, toroidal at (p & 63, m): [0..7] tile x, [8..15] tile y,
//   [16..22] tag x = (p.x >> 6) & 0x7F, [23..29] tag y, [31] valid; a stale entry's tag misses.
// The pool, bordered tiles, EM_VT_TILES a row:
//   albedo (display gamma) + coverage; normal xy, specular power (EncodeSpecPower, 0 on TruePBR land), gloss; RMAOS; height (EncodeHeight).
//   Bindless builds: TerrainVTAlbedo (t57), TerrainVTPool (t32) slice 0 the normals and slice 1 RMAOS, TerrainVTHeight (t68). The pool has as many
//   rows as the display needs, and no RMAOS slice when no TruePBR texture set is installed.
//   Others: TerrainVTPool (t32) slices 0 albedo, 1 normals, 2 RMAOS, 3 height in alpha, EM_VT_TILES rows.
// Sample takes gradients of absolute world xy; MipLevel is shared with TerrainVTFeedback.cs.hlsl.

#ifndef EM_TERRAIN_VT_HLSLI
#define EM_TERRAIN_VT_HLSLI

#define EM_VT_MIPS 12
#define EM_VT_PAGE_TEXELS 128
#define EM_VT_BORDER 8
#define EM_VT_TILE 144
#define EM_VT_TILES 64
// World units per texel at mip 0.
#define EM_VT_TEXEL0 0.125
// Texels of anisotropy the border can absorb on the major axis.
#define EM_VT_MAX_ANISO 8.0

#include "Common/OrgResources.hlsli"
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
#	include "Common/SharedData.hlsli"
#endif

ORG_HEADER_SRV(Texture2DArray<uint>, TerrainVTPageTable, 23)
ORG_HEADER_SRV(Texture2DArray<float4>, TerrainVTPool, 32)
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
ORG_HEADER_SRV(Texture2D<float4>, TerrainVTAlbedo, 57)
ORG_HEADER_SRV(Texture2D<float>, TerrainVTHeight, 68)
#endif
#if defined(DCLF_BINDLESS)
// Drawcall Limit Fix's draws take their samplers from the material, which gives no s7. Any linear sampler filters the pool
// the same: PoolGradients caps the footprint at EM_VT_MAX_ANISO texels, inside the tile's border, so neither the sampler's
// anisotropy nor its address mode reaches another tile. Every Lighting material gives s0.
#	define TerrainVTSampler SampColorSampler
#else
ORG_HEADER_SAMPLER(SamplerState, TerrainVTSampler, 7)
#endif

namespace TerrainVT
{
	/// Gamma that maps display-encoded stored albedo to the linear working spaces.
#define EM_VT_ALBEDO_GAMMA 2.2

	/// Stored albedo of shading-space albedo: display gamma where shading is linear (Linear Lighting, TruePBR), as is otherwise.
	float3 EncodeAlbedo(float3 working)
	{
#if defined(ENABLE_LL) || defined(TRUE_PBR)
		return pow(saturate(working), 1.0 / EM_VT_ALBEDO_GAMMA);
#else
		return saturate(working);
#endif
	}

	/// Shading-space albedo of stored albedo.
	float3 DecodeAlbedo(float3 stored)
	{
#if defined(ENABLE_LL) || defined(TRUE_PBR)
		return pow(abs(stored), EM_VT_ALBEDO_GAMMA);
#else
		return stored;
#endif
	}

	/// Smallest stored legacy specular power: two 5-bit steps of the BC3 blue channel, so block compression never
	/// rounds a legacy texel to 0, the TruePBR marker.
#define EM_VT_LEGACY_POWER_MIN (2.0 / 31.0)

	/// Stored specular power of a legacy texel: sqrt(power / 255) keeps the 5-bit channel's steps fine at the
	/// broad low powers Toksvig gives coarse pages. TruePBR texels store 0.
	float EncodeSpecPower(float power)
	{
		return max(sqrt(saturate(power / 255.0)), EM_VT_LEGACY_POWER_MIN);
	}

	/// Share of a filtered texel baked from TruePBR land: 1 at 0, 0 from the legacy minimum up.
	float PbrShare(float storedPower)
	{
		return saturate(1.0 - storedPower / EM_VT_LEGACY_POWER_MIN);
	}

	/// Stored height of a raw blended landscape height (HeightScale 1, TruePBR layer scales kept), clamped to +-1.
	float EncodeHeight(float raw)
	{
		return saturate(raw * 0.5 + 0.5);
	}

	float DecodeHeight(float stored)
	{
		return stored * 2.0 - 1.0;
	}

	struct Result
	{
		bool hit;
		float4 albedo;       // rgb premultiplied by a, a: coverage
		float4 normalGloss;  // xy: tangent-space normal * 0.5 + 0.5, w: gloss
		float4 rmaos;        // r roughness, g metallic, b AO, a specular level
	};

	/// Continuous mip matching the footprint of world gradients dx, dy (major axis / EM_VT_MAX_ANISO, the rest
	/// is anisotropic filtering).
	float MipLevel(float2 dx, float2 dy)
	{
		const float lx = length(dx);
		const float ly = length(dy);
		const float footprint = max(max(lx, ly) / EM_VT_MAX_ANISO, min(lx, ly));
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
		// Finer under a temporal upscaler, as the land's own textures are, so its accumulation gets the same detail.
		const float bias = SharedData::MipBias;
#else
		const float bias = 0.0;  // the D3D11 feedback pass has no SharedData
#endif
		return clamp(log2(max(footprint, 1e-6) / EM_VT_TEXEL0) + bias, 0.0, EM_VT_MIPS - 1.0);
	}

	/// Weight of mip floor(level) + 1 against floor(level): a fade around the half level, so the texel stays
	/// within 0.77-1.3x the footprint (the pool has no mip chain) and a mip change shows no line.
	float CoarserWeight(float level)
	{
		return saturate((frac(level) - 0.5) * 4.0 + 0.5);
	}

	/// Finest resident page over `worldXY` from mip `mip` up: its tile and mip; false when none.
	bool Lookup(float2 worldXY, uint mip, out uint2 tile, out uint foundMip)
	{
		tile = 0;
		foundMip = mip;
		for (uint m = mip; m < EM_VT_MIPS; m++) {
			const int2 page = (int2)floor(worldXY / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m)));
			const uint entry = TerrainVTPageTable.Load(int4(page & 63, m, 0));
			const uint2 tag = uint2(entry >> 16, entry >> 23) & 0x7F;
			if ((entry >> 31) != 0 && all(tag == (uint2)((page >> 6) & 0x7F))) {
				tile = uint2(entry & 0xFF, (entry >> 8) & 0xFF);
				foundMip = m;
				return true;
			}
		}
		return false;
	}

	/// Pool texel to UV, and whether RMAOS is stored.
	float2 PoolScale(out bool hasRmaos)
	{
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
		float3 size;
		TerrainVTPool.GetDimensions(size.x, size.y, size.z);
		hasRmaos = size.z > 1.0;
		return rcp(size.xy);
#else
		hasRmaos = true;
		return 1.0 / (EM_VT_TILES * EM_VT_TILE);
#endif
	}

	/// Pool UV of `worldXY` inside `tile` of mip `m`.
	float2 PoolUV(float2 worldXY, uint2 tile, uint m, float2 poolScale)
	{
		const float side = EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m);
		const float2 inPage = frac(worldXY / side);
		return (tile * EM_VT_TILE + EM_VT_BORDER + inPage * EM_VT_PAGE_TEXELS) * poolScale;
	}

	/// World-unit gradients to pool UV gradients at mip `m`, the major axis capped at EM_VT_MAX_ANISO texels.
	void PoolGradients(float2 dx, float2 dy, uint m, float2 poolScale, out float2 poolDX, out float2 poolDY)
	{
		const float toTexels = 1.0 / (EM_VT_TEXEL0 * (float)(1u << m));
		const float major = max(length(dx), length(dy)) * toTexels;
		const float2 scale = toTexels * min(1.0, EM_VT_MAX_ANISO / max(major, 1e-6)) * poolScale;
		poolDX = dx * scale;
		poolDY = dy * scale;
	}

	/// The finest resident page from mip `mip` up at `worldXY`; hit = false, fields zero, when none is.
	Result SampleMip(float2 worldXY, float2 dx, float2 dy, uint mip)
	{
		Result r;
		r.albedo = 0;
		r.normalGloss = 0;
		r.rmaos = 0;
		uint2 tile;
		uint m;
		r.hit = Lookup(worldXY, mip, tile, m);
		[branch] if (r.hit)
		{
			bool hasRmaos;
			const float2 poolScale = PoolScale(hasRmaos);
			const float2 uv = PoolUV(worldXY, tile, m, poolScale);
			float2 gx, gy;
			PoolGradients(dx, dy, m, poolScale, gx, gy);
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
			r.albedo = TerrainVTAlbedo.SampleGrad(TerrainVTSampler, uv, gx, gy);
			r.normalGloss = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 0), gx, gy);
			// What legacy land bakes there.
			r.rmaos = float4(1.0, 0.0, 1.0, 0.04);
			[branch] if (hasRmaos)
				r.rmaos = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 1), gx, gy);
#else
			r.albedo = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 0), gx, gy);
			r.normalGloss = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 1), gx, gy);
			r.rmaos = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 2), gx, gy);
#endif
		}
		return r;
	}

	/// Albedo, normal / gloss and RMAOS at absolute `worldXY`; dx, dy are its gradients from uniform control
	/// flow. hit = false, fields zero, when no page is resident.
	Result Sample(float2 worldXY, float2 dx, float2 dy)
	{
		const float level = MipLevel(dx, dy);
		const uint mip = (uint)level;
		const float w = CoarserWeight(level);
		Result r = SampleMip(worldXY, dx, dy, w < 1.0 ? mip : mip + 1);
		[branch] if (r.hit && w > 0.0 && w < 1.0)
		{
			const Result coarser = SampleMip(worldXY, dx, dy, mip + 1);
			if (coarser.hit) {
				r.albedo = lerp(r.albedo, coarser.albedo, w);
				r.normalGloss = lerp(r.normalGloss, coarser.normalGloss, w);
				r.rmaos = lerp(r.rmaos, coarser.rmaos, w);
			}
		}
		return r;
	}

	/// Specular power of a page texel's legacy share; the floor keeps a texel filtered against TruePBR from
	/// decoding a near-zero power (a lobe as wide as the hemisphere).
	float LegacyPower(Result r)
	{
		const float stored = max(r.normalGloss.z, EM_VT_LEGACY_POWER_MIN);
		return stored * stored * 255.0;
	}

	/// Blinn-Phong specular power and gloss of a page texel. On the TruePBR share (PbrShare) the roughness becomes
	/// the power (inverse of ShininessToRoughness) and the specular level the gloss, scaled by the Blinn-Phong
	/// normalization (s + 8) / 8 to keep the lobe's energy.
	void LegacySpecular(Result r, out float shininess, out float gloss)
	{
		const float roughness = clamp(r.rmaos.x, 0.05, 1.0);
		const float pbrShininess = 2.0 / (roughness * roughness * roughness * roughness) - 2.0;
		const float pbr = PbrShare(r.normalGloss.z);
		shininess = lerp(LegacyPower(r), pbrShininess, pbr);
		gloss = lerp(r.normalGloss.w, r.rmaos.w * (pbrShininess + 8.0) / 8.0, pbr);
	}

	/// TruePBR RMAOS of a page texel. A legacy page stores the defaults there, so on its share the specular power
	/// becomes the roughness (ShininessToRoughness), dielectric, with its gloss scaling the specular level.
	float4 PbrRmaos(Result r)
	{
		const float4 legacy = float4(sqrt(sqrt(2.0 / (LegacyPower(r) + 2.0))), 0.0, 1.0, 0.04 * r.normalGloss.w);
		return lerp(legacy, r.rmaos, PbrShare(r.normalGloss.z));
	}

	/// The page a height trace last resolved: traces and shadow rays walk a few texels, so most samples share it
	/// and skip the page-table walk.
	struct HeightPage
	{
		int2 page;  // at the requested mip
		uint2 tile;
		uint mip;  // the resident mip the tile holds
		bool hit;
	};

	HeightPage NoHeightPage()
	{
		HeightPage p;
		p.page = int2(0x7FFFFFFF, 0x7FFFFFFF);
		p.tile = 0;
		p.mip = 0;
		p.hit = false;
		return p;
	}

	/// Raw height at `worldXY` from mip `mip` alone (no mip blend), through the page cached in `cached`.
	float SampleHeightAt(float2 worldXY, uint mip, inout HeightPage cached)
	{
		const int2 page = (int2)floor(worldXY / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << mip)));
		[branch] if (any(page != cached.page))
		{
			cached.page = page;
			cached.hit = Lookup(worldXY, mip, cached.tile, cached.mip);
		}
		float stored = 0.5;
		[branch] if (cached.hit)
		{
			bool unusedRmaos;
			const float2 uv = PoolUV(worldXY, cached.tile, cached.mip, PoolScale(unusedRmaos));
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
			stored = TerrainVTHeight.SampleLevel(TerrainVTSampler, uv, 0);
#else
			stored = TerrainVTPool.SampleLevel(TerrainVTSampler, float3(uv, 3), 0).a;
#endif
		}
		return DecodeHeight(stored);
	}
}

#endif  // EM_TERRAIN_VT_HLSLI
