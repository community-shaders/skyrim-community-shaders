
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);

	// Half-resolution local-light contact shadows (LocalContactCS.hlsl): r/g = visibility, b/a = light index + 1.
	Texture2D<float4> LocalContactShadowTexture : register(t46);

	// Bilinear over the four nearest half-res texels; a texel that traced another light counts as lit.
	// shortcut: not depth-aware, so shadow can bleed about two pixels over silhouettes; add a bilateral weight if that shows.
	float GetLocalContactShadow(float2 screenPosition, uint lightIndex)
	{
		float2 p = screenPosition * 0.5 - 0.5;
		int2 base = int2(floor(p));
		float2 f = p - float2(base);
		float sum = 0.0;
		[unroll] for (int i = 0; i < 4; i++)
		{
			int2 o = int2(i & 1, i >> 1);
			float4 t = LocalContactShadowTexture.Load(int3(max(base + o, 0), 0));
			uint2 ids = uint2(round(t.zw * 65535.0));
			float visibility = ids.x == lightIndex + 1 ? t.x : (ids.y == lightIndex + 1 ? t.y : 1.0);
			sum += visibility * (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
		}
		return sum;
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
