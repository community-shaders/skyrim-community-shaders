
namespace ScreenSpaceShadows
{
	Texture2D<unorm float2> ScreenSpaceShadowsTexture : register(t45);

	// Half-resolution shadows of the two strongest local lights of each texel. LocalContactCS.hlsl describes the contents.
	// Nothing is bound while the pass is off, which GetDimensions reports as 0.
	Texture2D<uint2> LocalContactShadowTexture : register(t46);

	/** @brief The four texels of LocalContactShadowTexture around a pixel. */
	struct LocalContact
	{
		uint4 First, Second;  // Indices of the lights in LightLimitFix::lights
		float4 FirstVisibility, SecondVisibility;
		float4 Weights;  // 0 for texels of another surface, and for all while the pass is off
	};

	/** @brief Weight of a local-contact texel at view depth sampleZ for a receiver at centerZ: 1 at equal depth, 0 past about 5%. */
	float4 LocalContactDepthWeight(float4 sampleZ, float centerZ)
	{
		return saturate(1.0 - abs(sampleZ - centerZ) / (0.05 * centerZ + 1.0));
	}

	/** @brief Loads the shadows of local lights once per pixel, for GetLocalContactShadow. */
	LocalContact LoadLocalContact(float2 screenPosition, float viewZ)
	{
		LocalContact contact = (LocalContact)0;
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		[branch] if (width > 0)
		{
			float2 p = screenPosition * 0.5 - 0.5;
			int2 base = int2(floor(p)), last = int2(width, height) - 1;
			float2 f = p - float2(base);
			uint2 texel0 = LocalContactShadowTexture.Load(int3(clamp(base, 0, last), 0));
			uint2 texel1 = LocalContactShadowTexture.Load(int3(clamp(base + int2(1, 0), 0, last), 0));
			uint2 texel2 = LocalContactShadowTexture.Load(int3(clamp(base + int2(0, 1), 0, last), 0));
			uint2 texel3 = LocalContactShadowTexture.Load(int3(clamp(base + int2(1, 1), 0, last), 0));
			uint4 lights = uint4(texel0.x, texel1.x, texel2.x, texel3.x), values = uint4(texel0.y, texel1.y, texel2.y, texel3.y);
			contact.First = lights & 1023;
			contact.Second = lights >> 10 & 1023;
			contact.FirstVisibility = float4(values >> 16 & 255) / 255.0;
			contact.SecondVisibility = float4(values >> 24) / 255.0;
			contact.Weights = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y) * LocalContactDepthWeight(f16tof32(values & 0xFFFF), viewZ);
		}
		return contact;
	}

	/**
	 * @brief Visibility of a light flagged ContactShadow, by its index in LightLimitFix::lights. 1 for lights that were not traced.
	 * Texels without the light are left out: their surface faces away from it, or its shadow has faded as others are brighter.
	 */
	float GetLocalContactShadow(LocalContact contact, uint light)
	{
		float4 first = contact.Weights * float4(contact.First == light), second = contact.Weights * float4(contact.Second == light);
		float weight = dot(first + second, 1.0);
		return weight > 1e-3 ? (dot(first, contact.FirstVisibility) + dot(second, contact.SecondVisibility)) / max(weight, 1e-3) : 1.0;
	}

	/** @brief Self-shadowing for the lights GetLocalContactShadow covers, whose trace has no result on faces turned away from them. Blocks the light a normal map would still catch there; the fade hides the facets of smooth-shaded meshes. 1 while the pass is off. */
	float GetLocalContactFaceShadow(float3 faceNormal, float3 lightDirection)
	{
		uint width, height;
		LocalContactShadowTexture.GetDimensions(width, height);
		return width > 0 ? saturate(1.0 + 3.0 * dot(faceNormal, lightDirection)) : 1.0;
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
