// Rain curtains: distant sheets of heavy rain, beyond the rain shells. Traced at quarter resolution (CURTAINS_TRACE),
// then upsampled over the scene (CURTAINS_COMPOSITE). RealRain::DrawRainCurtains draws both right after the rain,
// while its targets and samplers are still bound. On the render graph the trace is a dispatch (CSHADER).

#include "RealRain/RainOrg.hlsli"
#if defined(CSHADER)
#	define RAIN_CURTAINS_RESOURCES(X)                 \
		X(SHARED, ConstantBuffer, Shared, 0)           \
		X(SAMPLER, SamplerState, SampSourceTexture, 0) \
		X(LATCH, RainSkyTable, RainSky, 0)             \
		X(LATCH, RainPassValues, RainPass, 1)          \
		X(SRV, Texture2D<float>, TexSceneDepth, 4)     \
		X(SRV, Texture2D<float4>, TexCurtains, 5)      \
		X(UAV, RWTexture2D<float4>, CurtainsRW, 0)
#else
#	define RAIN_CURTAINS_RESOURCES(X)                  \
		X(SHARED, ConstantBuffer, Shared, 0)            \
		X(SAMPLER, SamplerState, SampSourceTexture, 0)  \
		X(LATCH, RainSkyTable, RainSky, 0)              \
		X(LATCH, RainPassValues, RainPass, 1)           \
		X(SRV, Texture2D<float>, TexSceneDepth, 4)      \
		X(SRV, Texture2D<float4>, TexCurtains, 5)       \
		X(SRV, Texture2D<float4>, TexUnderwaterMask, 3) \
		X(SRV, Texture2D<float4>, TexDropSkyLight, 7)
#endif
#if defined(RAIN_ORG)
ORG_PUSH_BLOCK(RAIN_CURTAINS_RESOURCES(ORG_HANDLE))
RAIN_ORG_HEADER_RESOURCES
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "RealRain/Raindrop.hlsli"

namespace RainCurtains
{
	static const float Near = 200.0;               // m, horizontal: trace start. Curtains fade in up to NearFade, so nothing closer shows
	static const float Far = 6000.0;               // m, horizontal: trace end
	static const uint Samples = 12;                // Readings per ray, spaced evenly in log distance
	static const float Prefilter = 1.0;            // Spread per reading across sheets it crosses, as a share of its stretch, so sparse readings don't miss sheets
	static const float Scale = 4.0;                // Full-res pixels per traced pixel, each way. Mirrors RealRain::kCurtainScale
	static const float Erosion = 1.0;              // How much a curtain's trailing edge breaks into threads
	static const float FallbackCloudBase = 500.0;  // m above the camera, when there's no Physical Sky cloud to measure
	static const float CloudFade = 0.5;            // Share of a curtain's top height over which it fades into the cloud
	static const float CloudBlend = 0.6;           // Share of the cloud's distance over which the cloud in front folds over a curtain
	// sin(elevation): looking up you see into the cloud base, where a curtain has dissolved; fading early also keeps near
	// curtains from arching over the view
	static const float ZenithFadeStart = 0.25;
	static const float ZenithFadeEnd = 0.55;
	static const float NearFade = 800.0;    // m, horizontal: full strength from here. Up close you're inside the rain, not looking at it
	static const float TopLift = 1.2;       // Mean curtain top, in cloud base heights: tops reach into the cloud, which hides them
	static const float TopVariation = 0.3;  // Curtain tops vary by this share of the cloud base height
	static const float TopScale = 800.0;    // m size of the top height variation
	static const float TopTime = 120.0;     // s for the top heights to change
	// Far away, a whole storm cell's rain replaces single gusts: a larger, softer sheet field
	static const float CellScale = 8.0;     // Cell size and lifetime, in gust sheets
	static const float CellStart = 1200.0;  // m, horizontal: cells start replacing gusts
	static const float CellEnd = 2500.0;    // m, horizontal: cells only
	static const float CellStrength = 0.3;  // A cell's rain against a gust's; it's spread over a much deeper sheet
	static const float ShaftShade = 0.45;   // Curtains hang in their cloud's shadow, so they get this share of its light
	static const float Opacity = 4.0;       // Curtain Strength to optical depth: the slider's 2-60 spans faint shafts to solid cores
	static const float CloudOpacity = 0.3;  // Cloud opacity above which the cloud's colour is used instead of the sky's
	static const float CloudCover = 0.6;    // Cloud opacity above which curtains show in full; rain only falls from cloud
	static const float AmbientCap = 1.25;   // Max curtain brightness, in multiples of the sky's light
	// Each frame blends into the reprojected last one, averaging out noise. Only coverage and distance carry over; light is
	// computed fresh, so lightning shows on the frame it strikes. Last frame's reading is dropped where its ray ended at
	// another distance, as when grass moved off or onto the pixel: it traced other sheets and would trail as a ghost
	static const float HistoryWeight = 0.9;
	static const float HistoryDistance = 200.0;  // m: reprojection distance for rays with no sheet
	static const float DepthSharpness = 8.0;     // Upsampling depth falloff: 10% depth difference keeps ~half the weight
	static const float DepthMatch = 0.1;         // Depth weight a tap needs for full curtain: ~33% depth difference
}

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};

#ifdef VSHADER
VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout;
	const float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
	vsout.Position = float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	return vsout;
}
#endif

#if defined(PSHADER) || defined(CSHADER)
#	if defined(RAIN_ORG)
RAIN_CURTAINS_RESOURCES(ORG_RAIN_RESOURCE)
#		define SampUnderwaterMask SampSourceTexture
#		define SampCurtains SampSourceTexture
static float3 TextureSize = float3(RainPass.OcclusionSize, SharedData::BufferDim.zw);
#		define CURTAIN_HISTORY_WEIGHT RainPass.HistoryWeight
#	else
#		define CURTAIN_HISTORY_WEIGHT RainCurtains::HistoryWeight
SamplerState SampSourceTexture : register(s0);
SamplerState SampUnderwaterMask : register(s3);
SamplerState SampCurtains : register(s4);  // Linear clamp
Texture2D<float4> TexUnderwaterMask : register(t3);
Texture2D<float> TexSceneDepth : register(t4);
Texture2D<float4> TexCurtains : register(t5);      // x: coverage, y: coverage * distance, z: ray end (m). Trace reads last frame's, composite this frame's
Texture2D<float4> TexDropSkyLight : register(t7);  // Raindrop::DropSkyLight's table

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};
#		if defined(CSHADER)
RWTexture2D<float4> CurtainsRW : register(u0);
#		endif
#	endif

#	define LinearSampler SampSourceTexture
#	define SampColorSampler SampSourceTexture
#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		if defined(PHYSICAL_SKY)
#			include "PhysicalSky/Common.hlsli"
#			include "PhysicalSky/Lightning.hlsli"
#		endif
#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif
#		include "Common/ViewMedium.hlsli"
#	endif
#	include "RealRain/DropLight.hlsli"

/** @brief Camera-relative world position of the scene at a full-resolution pixel. */
float3 ScenePosition(float2 pixel)
{
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(pixel * SharedData::BufferDim.zw);
	const float depth = TexSceneDepth.Load(int3(pixel, 0));
	float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, depth, 1.0));
	return position.xyz / position.w;
}

/** @brief Distance in game units, capped so the sky compares as one far depth. */
float CappedDistance(float3 position)
{
	const float distance = length(position);
	return isfinite(distance) ? clamp(distance, 1.0, 1e8) : 1e8;
}

/**
 * @brief Height of the cloud base above the camera, in m. Read from Physical Sky's cloud cubemap depth straight up, which
 * lies a little inside the cloud, so curtains fade into it. Eases to FallbackCloudBase under thin cloud.
 */
float CloudBaseHeight()
{
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && SharedData::physSkyData.enableVolumetricClouds) {
		const float3 up = float3(0.0, 0.0, 1.0);
		const float opacity = 1.0 - PhysSky::TexVolCubeTr.SampleLevel(SampSourceTexture, up, 0);
		const float measured = PhysSky::TexVolCubeDepth.SampleLevel(SampSourceTexture, up, 0).x * 1000.0;  // km to m
		return lerp(RainCurtains::FallbackCloudBase, isfinite(measured) ? max(measured, 50.0) : RainCurtains::FallbackCloudBase,
			smoothstep(0.0, RainCurtains::CloudOpacity, opacity));
	}
#	endif
	return RainCurtains::FallbackCloudBase;
}

#	if defined(CURTAINS_TRACE)
float4 TraceCurtains(float2 position2D)
{
	const float2 pixel = min(position2D * RainCurtains::Scale, SharedData::BufferDim.xy - 1.0);
	const float3 scene = ScenePosition(pixel);
	const float3 direction = normalize(scene);
	const float horizontal = length(direction.xy);
	const float4 gust = SharedData::realRainSettings.Gust;
	const float sceneDistance = length(scene.xy) * GAME_UNIT_TO_M;  // m, horizontal
	// Sky pixels sit on the far plane, which turns with the camera. Trace them to Far so pitching doesn't move the readings
	const bool sky = TexSceneDepth.Load(int3(pixel, 0)) >= 1.0 - 1e-6;
	const float farEnd = sky ? RainCurtains::Far : min(isfinite(sceneDistance) ? sceneDistance : RainCurtains::Far, RainCurtains::Far);
	// z keeps the ray's end even with no curtain, so next frame can tell what was in front
	if (horizontal < 1e-3 || gust.w <= 0.0 || direction.z >= RainCurtains::ZenithFadeEnd || farEnd <= RainCurtains::Near)
		return float4(0.0, 0.0, farEnd, 0.0);
	const float metresToRay = 1.0 / (horizontal * GAME_UNIT_TO_M);  // Scales direction to the point at a horizontal distance in m

	// Sum the sheets' extra rain along the ray up to the scene. Each reading covers a stretch of along * logSpan
	const float logSpan = log(farEnd / RainCurtains::Near) / RainCurtains::Samples;
	const float jitter = 0.5;  // Fixed: the prefilter already makes readings position-independent, and jitter only adds grain
	const float cloudBase = CloudBaseHeight();
	// The steady rain between the shells and each reading hides it: m^2 of drops per m^3 is the light lost per m of ray.
	// With a view medium the composite applies its fog in front of the curtain, and in rain that fog is the rain's haze
	float extinction = Raindrop::CrossSection(Raindrop::MinimumDiameter, Raindrop::MaximumDiameter) / horizontal;
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (ViewAtmosphere::Enabled())
		extinction = 0.0;
#		endif
	// Width of a traced pixel per m of ray, for fading threads finer than it
	const float pixelAngle = 2.0 * RainCurtains::Scale / (abs(FrameBuffer::CameraProj[1][1]) * SharedData::BufferDim.y);
	float gathered = 0.0;
	float gatheredDistance = 0.0;
	[loop] for (uint i = 0; i < RainCurtains::Samples; ++i)
	{
		const float along = RainCurtains::Near * exp((i + jitter) * logSpan);
		const float3 position = direction * (along * metresToRay);
		const float height = position.z * GAME_UNIT_TO_M;
		// Each curtain's top dissolves at its own height, so the tops don't trace one flat ceiling
		const float3 topCell = float3((position.xy + FrameBuffer::CameraPosAdjust.xy) * GAME_UNIT_TO_M / RainCurtains::TopScale, gust.z / RainCurtains::TopTime);
		const float top = cloudBase * (RainCurtains::TopLift + RainCurtains::TopVariation * Raindrop::GustNoise(topCell, 0x3C6EF372u));
		const float belowCloud = smoothstep(0.0, 1.0, saturate((top - height) / (RainCurtains::CloudFade * top)));
		// Readings only climb, so none past the highest top can be below cloud
		if (height >= cloudBase * (RainCurtains::TopLift + RainCurtains::TopVariation))
			break;
		if (belowCloud <= 0.0)
			continue;
		const float blur = RainCurtains::Prefilter * along * logSpan;
		const float footprint = pixelAngle * along / horizontal;
		const float chance = SharedData::realRainSettings.CurtainChance;
		const float cellShare = smoothstep(RainCurtains::CellStart, RainCurtains::CellEnd, along);
		float rain = 0.0;
		[branch] if (cellShare < 1.0)
			rain += (1.0 - cellShare) * max(Raindrop::Gust(position, chance, RainCurtains::Erosion, blur, 1.0, footprint, direction.xy) - 1.0, 0.0);
		// A cell's rain takes (top - height) / StreakFall s to reach a height, so a new cell's rain front comes down from the
		// cloud and a dying cell's top peels off the cloud base. Gusts are wind and live shorter than that fall, so they don't
		[branch] if (cellShare > 0.0)
			rain += cellShare * RainCurtains::CellStrength * max(Raindrop::Gust(position, chance, RainCurtains::Erosion, blur, RainCurtains::CellScale, footprint, direction.xy, max(top - height, 0.0) / Raindrop::StreakFall) - 1.0, 0.0);
		const float inFront = exp(-extinction * (along - RainCurtains::Near));
		const float sheet = rain * belowCloud * inFront * smoothstep(RainCurtains::Near, RainCurtains::NearFade, along) * along * logSpan;
		gathered += sheet;
		gatheredDistance += sheet * along;
	}
	gathered *= 1.0 - smoothstep(RainCurtains::ZenithFadeStart, RainCurtains::ZenithFadeEnd, direction.z);
	const float meanDistance = gathered > 0.0 ? gatheredDistance / gathered : RainCurtains::HistoryDistance;
	// Opacity from the drops' summed cross-section
	const float alpha = gathered > 0.0 ? saturate(1.0 - exp(-RainCurtains::Opacity * SharedData::realRainSettings.CurtainStrength * Raindrop::CrossSection(Raindrop::MinimumDiameter, Raindrop::MaximumDiameter) * gathered)) : 0.0;
	float2 traced = float2(alpha, alpha * meanDistance);

	// Blend with last frame, reprojected at the sheets' mean distance. Sheets drift slowly, so only camera motion is reprojected.
	// The blend fades out as last frame's ray end departs from this one's, with the upsample's depth falloff
	const float3 position = direction * (meanDistance * metresToRay);
	const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
	const float2 previousUV = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
	if (SharedData::ResetHistory == 0u && clip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0)) {
		const float3 history = TexCurtains.SampleLevel(SampCurtains, FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(previousUV), 0).xyz;
		if (all(isfinite(history))) {
			const float sameEnd = exp(-RainCurtains::DepthSharpness * abs(log(max(history.z, 1e-3) / max(farEnd, 1e-3))));
			traced = lerp(traced, history.xy, CURTAIN_HISTORY_WEIGHT * sameEnd);
		}
	}
	return float4(traced, farEnd, 0.0);
}

#		ifdef CSHADER
[numthreads(8, 8, 1)] void main(uint2 texel : SV_DispatchThreadID) {
	CurtainsRW[texel] = TraceCurtains(float2(texel) + 0.5);
}
#		else
float4 main(VS_OUTPUT input) : SV_Target0
{
	return TraceCurtains(input.Position.xy);
}
#		endif
#	endif

#	if defined(CURTAINS_COMPOSITE)
/**
 * @brief Linear light of the cloud base above a curtain. Reads Physical Sky's cloud cubemap towards the point on the cloud
 * base straight above the curtain, so the colour doesn't change with where the camera looks.
 * @param direction View direction to the curtain.
 * @param horizontalDistance m from the camera to the curtain, horizontally.
 * @param cloudBase m from the camera up to the cloud base.
 * @param fallback Light used where the cloud is thin or not volumetric.
 * @param opacity Out: opacity of the cloud above the curtain: Physical Sky's, else the vanilla cloud layers' cover, else 1.
 */
float3 CloudBaseLight(float3 direction, float horizontalDistance, float cloudBase, float3 fallback, out float opacity)
{
	opacity = 1.0;
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && SharedData::physSkyData.enableVolumetricClouds) {
		const float2 across = direction.xy / max(length(direction.xy), 1e-6) * horizontalDistance;
		const float3 toBase = normalize(float3(across, cloudBase));
		opacity = 1.0 - PhysSky::TexVolCubeTr.SampleLevel(SampSourceTexture, toBase, 0);
		// Luminance is premultiplied by coverage; dividing leaves the cloud's own colour
		const float3 cloud = PhysSky::TexVolCubeLum.SampleLevel(SampSourceTexture, toBase, 0).rgb / max(opacity, 1e-3);
		return lerp(fallback, cloud, smoothstep(0.0, RainCurtains::CloudOpacity, opacity));
	}
#		endif
	// The vanilla cloud layers: one colour and cover for the whole sky
	const float4 vanillaCloud = SharedData::realRainSettings.CloudColor;
	if (SharedData::realRainSettings.SkyUpper.w > 0.0 && vanillaCloud.w > 0.0) {
		opacity = vanillaCloud.w;
		return lerp(fallback, ColorManagement::SceneToLinear(max(vanillaCloud.rgb, 0.0)), smoothstep(0.0, RainCurtains::CloudOpacity, opacity));
	}
	return fallback;
}

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

PS_OUTPUT main(VS_OUTPUT input)
{
	// Scenery in front of the trace start hides curtains outright, so the soft traced edge never spills over it
	const float3 scene = ScenePosition(input.Position.xy);
	if (length(scene.xy) * GAME_UNIT_TO_M <= RainCurtains::Near)
		discard;
	if (TexUnderwaterMask.Sample(SampUnderwaterMask, TextureSize.yz * input.Position.xy).x >= 1.0)
		discard;
	float2 tracedSize;
	TexCurtains.GetDimensions(tracedSize.x, tracedSize.y);
	// Depth-aware upsample: 3x3 traced pixels, weighted by a 1.5-pixel tent and by how close each one's depth is to this
	// pixel's, so curtains don't bleed across silhouettes
	const float2 traced = input.Position.xy / RainCurtains::Scale - 0.5;
	const int2 base = int2(round(traced));
	const float ownDistance = CappedDistance(scene);
	float2 curtains = 0.0;
	float weightSum = 0.0;
	float bestMatch = 0.0;  // Closest depth among the taps, as a depth weight
	[unroll] for (uint tap = 0; tap < 9; ++tap)
	{
		const int2 corner = int2(tap % 3u, tap / 3u) - 1;
		const int2 texel = clamp(base + corner, 0, int2(tracedSize) - 1);
		const float2 bilinear = max(1.5 - abs(float2(base + corner) - traced), 0.0);
		// Depth at the full-res pixel the trace read, as in CURTAINS_TRACE
		const float tapDistance = CappedDistance(ScenePosition(min((texel + 0.5) * RainCurtains::Scale, SharedData::BufferDim.xy - 1.0)));
		const float match = exp(-RainCurtains::DepthSharpness * abs(log(tapDistance / ownDistance)));
		bestMatch = max(bestMatch, match);
		const float weight = bilinear.x * bilinear.y * (match + 1e-3);
		curtains += weight * TexCurtains.Load(int3(texel, 0)).xy;
		weightSum += weight;
	}
	curtains /= max(weightSum, 1e-6);
	const float meanDistance = curtains.y / max(curtains.x, 1e-6);
	// Where every tap traced a different depth, such as a thin silhouette that fell between them all, their curtains lie
	// behind or in front of this pixel's scenery: the normalisation above would restore them in full, so they fade out
	float alpha = saturate(curtains.x) * saturate(bestMatch / RainCurtains::DepthMatch);
	if (alpha <= 1e-4)
		discard;
	const float3 direction = normalize(scene);
	const float rayLength = meanDistance / max(length(direction.xy) * GAME_UNIT_TO_M, 1e-6);  // Game units along the ray to the curtain

	// Drop light as for the shells (transmitted from behind plus a little reflected), replaced by the cloud's colour under thick cloud
	const float3 sky = Raindrop::DropSkyLight(TexDropSkyLight, direction);
	const float cloudBase = CloudBaseHeight();
	float cloudOpacity;
	float3 cloud = CloudBaseLight(direction, meanDistance, cloudBase, sky, cloudOpacity);
	// No curtain under thin cloud or a gap
	alpha *= smoothstep(0.0, RainCurtains::CloudCover, cloudOpacity);
	// Cap at the scene's ambient, or a moonlit cloud's colour makes curtains glow at night
	const float cloudLuminance = Color::RGBToLuminance(cloud);
	const float ambientLuminance = RainCurtains::AmbientCap * Color::RGBToLuminance(Raindrop::SkyLight(float3(0.0, 0.0, 1.0)));
	cloud *= min(1.0, ambientLuminance / max(cloudLuminance, 1e-6));
#		if defined(PHYSICAL_SKY)
	// Lightning, added after the cap so curtains show in the flash at night. Lit like a matte surface: illuminance / pi
	cloud += Lightning::Incident(direction * rayLength + FrameBuffer::CameraPosAdjust.xyz) * Math::INV_PI;
#		endif
	// Near the cloud base the shade lifts to the cloud's own light, so the top blends into the cloud instead of banding
	const float height = direction.z * rayLength * GAME_UNIT_TO_M;  // m above the camera
	const float intoCloud = smoothstep(cloudBase * (1.0 - RainCurtains::CloudFade), cloudBase, height);
	float3 color = ColorManagement::LinearToScene(cloud * lerp(RainCurtains::ShaftShade, 1.0, intoCloud));
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	// Haze in front of the curtain, sampled as the sky samples it: only as far as the curtain, and with the cloud's own
	// light in front where the curtain is behind cloud, folded in over a long stretch so the top blends into the cloud.
	// Never more haze than the sky beside it, so it can't wash out paler.
	// Air only: the screen-space clouds cover the sky but not terrain, which would cut curtains along ridge lines
	if (SharedData::PostWaterComposite) {
		const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(direction * rayLength, uv, SampSourceTexture, false, RainCurtains::CloudBlend);
		color = ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, medium.luminance);
	}
#		endif

	PS_OUTPUT psout;
	psout.Color = float4(PreExposure::Encode(color), alpha);
	psout.Normal = float4(0, 1, 0, alpha);
	return psout;
}
#	endif
#endif
