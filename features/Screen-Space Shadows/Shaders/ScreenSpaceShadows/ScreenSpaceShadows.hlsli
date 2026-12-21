
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);

	// Half-resolution local-light contact visibility (LocalContactCS.hlsl): the contribution-weighted mean over
	// the clustered lights at the pixel, so it applies to every clustered light alike.
	Texture2D<float> LocalContactShadowTexture : register(t46);

	// Bilinear over the four nearest half-res texels.
	// shortcut: not depth-aware, so shadow can bleed about two pixels over silhouettes; add a bilateral weight if that shows.
	float GetLocalContactShadow(float2 screenPosition)
	{
		float2 p = screenPosition * 0.5 - 0.5;
		int2 base = int2(floor(p));
		float2 f = p - float2(base);
		float4 v = float4(
			LocalContactShadowTexture.Load(int3(max(base, 0), 0)),
			LocalContactShadowTexture.Load(int3(max(base + int2(1, 0), 0), 0)),
			LocalContactShadowTexture.Load(int3(max(base + int2(0, 1), 0), 0)),
			LocalContactShadowTexture.Load(int3(max(base + int2(1, 1), 0), 0)));
		return lerp(lerp(v.x, v.y, f.x), lerp(v.z, v.w, f.x), f.y);
	}

	float2 GetScreenSpaceShadows(float3 screenPosition, float2 uv, float noise)
	{
		return ScreenSpaceShadowsTexture.Load(int3(int2(screenPosition.xy), 0)).xy;
	}

	float GetScreenSpaceShadow(float3 screenPosition, float2 uv, float noise)
	{
		return GetScreenSpaceShadows(screenPosition, uv, noise).x;
	}

	// Depth only represents the visible face. Back-side rays would shadow the receiver itself.
	float GetThinSurfaceScreenSpaceShadow(float3 screenPosition, float2 uv, float noise, float faceNdotL)
	{
		float weight = saturate(4.0 * faceNdotL);
		float shadow = 1.0;
		[branch] if (weight > 0.0)
			shadow = lerp(1.0, GetScreenSpaceShadow(screenPosition, uv, noise), weight);
		return shadow;
	}
}
