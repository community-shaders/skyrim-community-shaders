
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);

	/** @brief Weight of a local-contact texel at view depth sampleZ for a receiver at centerZ: 1 at equal depth, 0 past about 5%. Shared by the blur and the upsample. */
	float LocalContactDepthWeight(float sampleZ, float centerZ)
	{
		return saturate(1.0 - abs(sampleZ - centerZ) / (0.05 * centerZ + 1.0));
	}

#if !defined(ORG_HEADER_RESOURCES)
	// Half-resolution local-light contact shadows (LocalContactCS.hlsl): r = contribution-weighted mean occlusion
	// of the clustered lights not in LightFlags::ContactShadowExcluded, g = linear view depth; r is -1 where no light
	// reaches the surface. Apply it to those lights only.
	// While the pass is off GetDimensions reports 0 (nothing bound) or, in the graph modes, one texel.
	// DCLF_ORG: every scene draw of Drawcall Limit Fix. Its grass undefines DCLF_BINDLESS.
#	if defined(CS_ORG_BINDLESS) || defined(DCLF_ORG)
	Texture2D<float2> LocalContactShadowTexture : register(t21);  // t46 is the graph water's refraction
#	else
	Texture2D<float2> LocalContactShadowTexture : register(t46);
#	endif

	/** @brief Visibility for clustered local lights not excluded from contact shadows; 1 while the pass is off. Depth-aware bilinear upsample. */
	float GetLocalContactShadow(float2 screenPosition, float viewZ)
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		float visibility = 1.0;
		[branch] if (width > 1)
		{
			float2 p = screenPosition * 0.5 - 0.5;
			int2 base = int2(floor(p));
			float2 f = p - float2(base);
			float sum = 0.0;
			float weight = 0.0;
			[unroll] for (int i = 0; i < 4; i++)
			{
				int2 o = int2(i & 1, i >> 1);
				float2 t = LocalContactShadowTexture.Load(int3(clamp(base + o, 0, int2(width, height) - 1), 0));
				float w = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * LocalContactDepthWeight(t.y, viewZ) * (t.x >= 0.0);
				sum += t.x * w;
				weight += w;
			}
			visibility = weight > 1e-3 ? 1.0 - sum / weight : 1.0;
		}
		return visibility;
	}

	/** @brief Self-shadowing for the lights GetLocalContactShadow covers, whose trace has no result on faces turned away from them. Blocks the light a normal map would still catch there; the fade hides the facets of smooth-shaded meshes. 1 while the pass is off. */
	float GetLocalContactFaceShadow(float3 faceNormal, float3 lightDirection)
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		return width > 1 ? saturate(1.0 + 3.0 * dot(faceNormal, lightDirection)) : 1.0;
	}
#else
	// Graph passes and the menu's models are not drawn over the scene's depth, which the contact shadows are traced in.
	float GetLocalContactShadow(float2 screenPosition, float viewZ)
	{
		return 1.0;
	}

	float GetLocalContactFaceShadow(float3 faceNormal, float3 lightDirection)
	{
		return 1.0;
	}
#endif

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
