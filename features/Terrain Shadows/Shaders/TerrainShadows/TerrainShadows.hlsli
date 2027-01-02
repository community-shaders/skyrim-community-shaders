#include "Common/OrgResources.hlsli"

namespace TerrainShadows
{
	ORG_HEADER_SRV(Texture2D<float2>, ShadowHeightTexture, 60)

	// Lowers shadow heights to hide self-shadowing from the coarse heightmap.
	static const float SelfShadowBias = 256.0;

	float2 GetTerrainShadowUV(float2 xy)
	{
		return xy * SharedData::terraOccSettings.Scale.xy + SharedData::terraOccSettings.Offset.xy;
	}

	float GetTerrainZ(float norm_z)
	{
		return lerp(SharedData::terraOccSettings.ZRange.x, SharedData::terraOccSettings.ZRange.y, norm_z) - SelfShadowBias;
	}

	float2 GetTerrainZ(float2 norm_z)
	{
		return float2(GetTerrainZ(norm_z.x), GetTerrainZ(norm_z.y));
	}

	/** @brief The heightmap lookup at one xy, so several heights over the same texel can be shaded from one read (GetColumnShadow). */
	struct ShadowColumn
	{
		bool lit;  // terrain shadows off, or outside the heightmap
		float2 shadowHeight;
		float lowerHeight;
		float transitionHeight;
	};

	/** @brief Reads the shadow heights at worldXY; the z transition is at least minBlur wide, so a volume sample can span its cell. */
	ShadowColumn GetShadowColumn(const float2 worldXY, SamplerState samp, float minBlur)
	{
		ShadowColumn column = (ShadowColumn)0;
		float2 uv = GetTerrainShadowUV(worldXY);
		column.lit = !SharedData::terraOccSettings.EnableTerrainShadow || any(uv < 0.0) || any(uv > 1.0);
		if (column.lit)
			return column;
		// Stop at the last texel centre: some callers' samplers wrap.
		float2 dims;
		ShadowHeightTexture.GetDimensions(dims.x, dims.y);
		uv = min(uv, 1.0 - 0.5 / dims);
		column.shadowHeight = GetTerrainZ(ShadowHeightTexture.SampleLevel(samp, uv, 0));
		// Blurring in z hides the heightmap's xy resolution; capped by the bias so lit flat terrain stays lit.
		float zBlur = max(min(SharedData::terraOccSettings.ZBlur, SelfShadowBias), minBlur);
		column.lowerHeight = column.shadowHeight.y - zBlur;
		column.transitionHeight = column.shadowHeight.x + zBlur - column.lowerHeight;
		return column;
	}

	ShadowColumn GetShadowColumn(const float2 worldXY, SamplerState samp)
	{
		return GetShadowColumn(worldXY, samp, 0.0);
	}

	/** @brief Terrain shadow at height worldZ over the column's texel. */
	float GetColumnShadow(ShadowColumn column, float worldZ)
	{
		if (column.lit)
			return 1.0;
		if (column.transitionHeight <= 0.0)
			return worldZ >= column.shadowHeight.x ? 1.0 : 0.0;
		return saturate((worldZ - column.lowerHeight) / column.transitionHeight);
	}

	/** @brief Terrain shadow whose z transition is at least minBlur wide, so a volume sample can span its cell. */
	float GetTerrainShadow(const float3 worldPos, SamplerState samp, float minBlur)
	{
		return GetColumnShadow(GetShadowColumn(worldPos.xy, samp, minBlur), worldPos.z);
	}

	float GetTerrainShadow(const float3 worldPos, SamplerState samp)
	{
		return GetTerrainShadow(worldPos, samp, 0.0);
	}
}
