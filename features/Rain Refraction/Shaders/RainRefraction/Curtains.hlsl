// Rain curtains: the rain the gusts gather into sheets, out across the land beyond the rain shells, so curtains of rain
// sweep across valleys. They are wide and soft, so they are traced at a quarter of the resolution (CURTAINS_TRACE) and
// composited over the scene (CURTAINS_COMPOSITE), both as full-screen triangles drawn by RainRefraction::DrawRainCurtains
// right after the rain draw, while its targets and samplers are still bound.

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "RainRefraction/Raindrop.hlsli"

namespace RainCurtains
{
	static const float Near = 40.0;   // m, horizontal: where the rain shells end. Mirrors RainLayers::Edges
	static const float Far = 6000.0;  // m, horizontal: far enough that the air in front tints them as it does the clouds
	static const uint Samples = 12;   // Gust readings along each ray, even in log distance
	// Each reading sees the sheets spread over this share of the stretch it stands for, so even spacing sums a sheet's
	// rain whether a reading lands in its core or beside it
	static const float Prefilter = 1.0;
	static const float Scale = 4.0;   // Full-resolution pixels per traced pixel, each way. Mirrors RainRefraction::kCurtainScale
	// A sheet holds the rain its gust swept out of a few hundred metres of air into a band a few dozen thick, so it is a
	// shaft of rain many times heavier than the weather's
	static const float Gathering = 10.0;  // Times the weather's rain a sheet's core holds
	// Only the strongest gusts gather a curtain that shows from afar, a share of the sheets felt close by that Curtain
	// Amount sets (RainRefractionSettings::CurtainChance, a subset of Raindrop::GustChance)
	static const float Erosion = 1.0;  // How far a curtain's trailing side breaks into threads and its foot spreads
	// Rain falls out of the cloud base, so a curtain thins as it rises into the cloud and its light turns to the cloud's;
	// looking steeply up, one looks up a curtain end on into the cloud, where it shows no shape, so they also fade towards
	// the zenith
	static const float FallbackCloudBase = 500.0;  // m above the camera, where Physical Sky has no cloud overhead to measure
	static const float CloudFade = 0.8;         // Share of the height below the cloud base over which a curtain melts into it
	static const float ZenithFadeStart = 0.45;  // Sine of the elevation at which the curtains start fading
	static const float ZenithFadeEnd = 0.8;     // ... and are gone
	// Close by one stands inside the rain a sheet gathers rather than looking at it, so curtains build up with distance
	static const float NearFade = 600.0;  // m, horizontal: where a sheet shows at full strength
	// From afar one sees no single gust but a whole storm cell's rain: a veil kilometres wide, soft-edged and darkest in
	// its core. The gusts' sheets give way to a field of sheets this many times their size over the stretch below, each
	// reading taking one field or the other except within it.
	static const float CellScale = 8.0;      // Times a gust sheet's size and lifetime a cell's rain takes: 2-4.5 km long, 200 m deep
	static const float CellStart = 1200.0;   // m, horizontal: where the cells' rain starts taking over from the gusts'
	static const float CellEnd = 2500.0;     // m, horizontal: where only the cells' rain is left
	static const float CellStrength = 0.3;   // Rain a cell's sheet gathers against a gust's, which spreads it over a sheet many times deeper
	// A curtain hangs in the shadow of the storm cloud that feeds it, so the light in it is dimmer and greyer than the open
	// sky's. The haze in front of it is the open air's, so near curtains stand as grey columns and far ones fade into it.
	static const float ShaftShade = 0.7;  // Share of its cloud's light a curtain's rain scatters
	static const float CloudOpacity = 0.3;  // Cloud opacity from which its own colour is trusted over the sky's
	static const float CloudCover = 0.6;    // Opacity of the cloud above from which a curtain shows in full; rain falls only from cloud
	static const float AmbientCap = 1.25;   // Times the sky's light the cloud's light may reach in a curtain
	// Each traced frame is blended into the last, reprojected, so the per-pixel jitter of the readings averages out. Only
	// coverage and distance carry over; the light is worked out fresh each frame, so Physical Sky's lightning lights the
	// curtains on the frame it strikes and leaves them with it
	static const float HistoryWeight = 0.9;
	static const float HistoryDistance = 200.0;  // m: where a ray with no sheet on it reprojects from
	// How sharply the composite turns down a traced pixel whose depth differs from its own: at 8 a tenth's difference
	// in distance keeps about half the weight, a doubling almost none
	static const float DepthSharpness = 8.0;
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

#ifdef PSHADER
SamplerState SampSourceTexture : register(s0);
SamplerState SampUnderwaterMask : register(s3);
SamplerState SampCurtains : register(s4);  // Linear clamp; bound by RainRefraction::DrawRainCurtains for both passes
Texture2D<float4> TexUnderwaterMask : register(t3);
Texture2D<float> TexSceneDepth : register(t4);  // The depth the rain is tested against; bound by RainRefraction::DrawRainCurtains
Texture2D<float2> TexCurtains : register(t5);   // The traced curtains, coverage and coverage-weighted distance: last frame's for the trace, this frame's for the composite

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};

#	define LinearSampler SampSourceTexture
#	define SampColorSampler SampSourceTexture
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#		include "PhysicalSky/Lightning.hlsli"
#	endif
#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif
#		include "Common/ViewMedium.hlsli"
#	endif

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
 * @brief Height above the camera, in m, of the cloud the rain falls from: where Physical Sky's clouds are straight
 * overhead, read from its cloud cubemap's depth, else a typical base. That depth is the cloud's density-weighted
 * distance, a little inside it, so the curtains melt into the cloud rather than stopping under it. Under a gap there is
 * no cloud to measure, so it eases to the typical base; kept a little above the camera so a camera up in the cloud
 * still divides by a sensible height.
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
float2 main(VS_OUTPUT input) : SV_Target0
{
	const float2 pixel = min(input.Position.xy * RainCurtains::Scale, SharedData::BufferDim.xy - 1.0);
	const float3 scene = ScenePosition(pixel);
	const float3 direction = normalize(scene);
	const float horizontal = length(direction.xy);
	const float4 gust = SharedData::rainRefractionSettings.Gust;
	if (horizontal < 1e-3 || gust.w <= 0.0 || direction.z >= RainCurtains::ZenithFadeEnd)
		return 0.0;
	const float sceneDistance = length(scene.xy) * GAME_UNIT_TO_M;  // m, horizontal
	// The sky is drawn at the far plane, which turns with the camera: a ray through it runs the curtains' full reach,
	// so looking up or down never moves the readings along it
	const bool sky = TexSceneDepth.Load(int3(pixel, 0)) >= 1.0 - 1e-6;
	const float farEnd = sky ? RainCurtains::Far : min(isfinite(sceneDistance) ? sceneDistance : RainCurtains::Far, RainCurtains::Far);
	if (farEnd <= RainCurtains::Near)
		return 0.0;
	const float metresToRay = 1.0 / (horizontal * GAME_UNIT_TO_M);  // Scales direction to the point at a horizontal distance in m

	// The rain the sheets gather beyond the rain's mean, summed through the stretch of the ray in front of the scene.
	// Readings are spaced evenly in log distance, closer together near the camera where a sheet spans more of the view;
	// each stands for a stretch as long as its distance times the log step.
	const float logSpan = log(farEnd / RainCurtains::Near) / RainCurtains::Samples;
	// Each reading sees the sheets prefiltered over the stretch it stands for, so evenly spaced readings sum a sheet's
	// rain the same wherever they fall and need no jitter: any would only show as grain
	const float jitter = 0.5;
	const float cloudBase = CloudBaseHeight();
	float gathered = 0.0;
	float gatheredDistance = 0.0;
	[loop] for (uint i = 0; i < RainCurtains::Samples; ++i)
	{
		const float along = RainCurtains::Near * exp((i + jitter) * logSpan);
		const float3 position = direction * (along * metresToRay);
		const float height = position.z * GAME_UNIT_TO_M;
		const float belowCloud = smoothstep(0.0, 1.0, saturate((cloudBase - height) / (RainCurtains::CloudFade * cloudBase)));
		if (belowCloud <= 0.0)
			break;
		const float blur = RainCurtains::Prefilter * along * logSpan;
		const float chance = SharedData::rainRefractionSettings.CurtainChance;
		const float cellShare = smoothstep(RainCurtains::CellStart, RainCurtains::CellEnd, along);
		float rain = 0.0;
		[branch] if (cellShare < 1.0)
			rain += (1.0 - cellShare) * max(Raindrop::Gust(position, chance, RainCurtains::Erosion, blur) - 1.0, 0.0);
		[branch] if (cellShare > 0.0)
			rain += cellShare * RainCurtains::CellStrength * max(Raindrop::Gust(position, chance, RainCurtains::Erosion, blur, RainCurtains::CellScale) - 1.0, 0.0);
		const float sheet = rain * belowCloud * smoothstep(RainCurtains::Near, RainCurtains::NearFade, along) * along * logSpan;
		gathered += sheet;
		gatheredDistance += sheet * along;
	}
	gathered *= 1.0 - smoothstep(RainCurtains::ZenithFadeStart, RainCurtains::ZenithFadeEnd, direction.z);
	const float meanDistance = gathered > 0.0 ? gatheredDistance / gathered : RainCurtains::HistoryDistance;
	// The light the gathered rain blocks, by the drops' summed cross-section through the sheets
	const float alpha = gathered > 0.0 ? saturate(1.0 - exp(-RainCurtains::Gathering * Raindrop::CrossSection(Raindrop::MinimumDiameter, Raindrop::MaximumDiameter) * gathered)) : 0.0;
	float2 traced = float2(alpha, alpha * meanDistance);

	// Last frame's curtains where this pixel's sheets were then. They drift slowly, so the camera's motion is all that moves them
	const float3 position = direction * (meanDistance * metresToRay);
	const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(position + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz, 1.0));
	const float2 previousUV = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
	if (SharedData::ResetHistory == 0u && clip.w > 0.0 && all(previousUV > 0.0) && all(previousUV < 1.0)) {
		const float2 history = TexCurtains.SampleLevel(SampCurtains, FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(previousUV), 0);
		if (all(isfinite(history)))
			traced = lerp(traced, history, RainCurtains::HistoryWeight);
	}
	return traced;
}
#	endif

#	if defined(CURTAINS_COMPOSITE)
/**
 * @brief Linear light of the cloud base over a curtain: Physical Sky's volumetric cloud where it is thick enough to show its
 * own colour, read from its cubemap in the direction of the cloud base straight above the curtain, so the colour stays
 * the same wherever the camera looks; else the given light.
 * @param direction View direction to the curtain.
 * @param horizontalDistance m from the camera to the curtain's rain, horizontally.
 * @param cloudBase m from the camera up to the cloud base.
 * @param fallback Light used where the cloud is thin or not volumetric.
 * @param opacity Out: opacity of the cloud over the curtain, 1 without Physical Sky's clouds to read it from.
 */
float3 CloudBaseLight(float3 direction, float horizontalDistance, float cloudBase, float3 fallback, out float opacity)
{
	opacity = 1.0;
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && SharedData::physSkyData.enableVolumetricClouds) {
		const float2 across = direction.xy / max(length(direction.xy), 1e-6) * horizontalDistance;
		const float3 toBase = normalize(float3(across, cloudBase));
		opacity = 1.0 - PhysSky::TexVolCubeTr.SampleLevel(SampSourceTexture, toBase, 0);
		// The in-scattered light is weighted by coverage, so dividing by it leaves the cloud's own colour
		const float3 cloud = PhysSky::TexVolCubeLum.SampleLevel(SampSourceTexture, toBase, 0).rgb / max(opacity, 1e-3);
		return lerp(fallback, cloud, smoothstep(0.0, RainCurtains::CloudOpacity, opacity));
	}
#		endif
	return fallback;
}
struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

PS_OUTPUT main(VS_OUTPUT input)
{
	// Scenery nearer than the curtains begin hides them outright, so the soft traced edge never spills over it
	const float3 scene = ScenePosition(input.Position.xy);
	if (length(scene.xy) * GAME_UNIT_TO_M <= RainCurtains::Near)
		discard;
	if (TexUnderwaterMask.Sample(SampUnderwaterMask, TextureSize.yz * input.Position.xy).x >= 1.0)
		discard;
	float2 tracedSize;
	TexCurtains.GetDimensions(tracedSize.x, tracedSize.y);
	// Depth-aware upsampling: the traced pixels in a 3x3 block around this one count by a tent 1.5 traced pixels wide,
	// soft enough that sharp fronts and threads show no steps, and by how near the depth each was traced at lies to this
	// pixel's, so across a silhouette a pixel takes the curtain only from traced pixels on its own side
	const float2 traced = input.Position.xy / RainCurtains::Scale - 0.5;
	const int2 base = int2(round(traced));
	const float ownDistance = CappedDistance(scene);
	float2 curtains = 0.0;
	float weightSum = 0.0;
	[unroll] for (uint tap = 0; tap < 9; ++tap)
	{
		const int2 corner = int2(tap % 3u, tap / 3u) - 1;
		const int2 texel = clamp(base + corner, 0, int2(tracedSize) - 1);
		const float2 bilinear = max(1.5 - abs(float2(base + corner) - traced), 0.0);
		// The full-resolution pixel the trace read its depth at, as CURTAINS_TRACE does
		const float tapDistance = CappedDistance(ScenePosition(min((texel + 0.5) * RainCurtains::Scale, SharedData::BufferDim.xy - 1.0)));
		const float weight = bilinear.x * bilinear.y * (exp(-RainCurtains::DepthSharpness * abs(log(tapDistance / ownDistance))) + 1e-3);
		curtains += weight * TexCurtains.Load(int3(texel, 0));
		weightSum += weight;
	}
	curtains /= max(weightSum, 1e-6);
	const float meanDistance = curtains.y / max(curtains.x, 1e-6);
	float alpha = saturate(curtains.x);
	if (alpha <= 1e-4)
		discard;
	const float3 direction = normalize(scene);

	// The rain falls out of the cloud over it and hangs in its shadow, so the shaft takes that cloud's colour, dimmed: a
	// sub-pixel drop passes on the light from behind it, plus a faint reflection of the light around it
	const float3 sky = Raindrop::SkyLight(direction) * Raindrop::MeanTransmittance + Raindrop::SkyLight(-direction) * Raindrop::MeanReflectance;
	const float cloudBase = CloudBaseHeight();
	float cloudOpacity;
	float3 cloud = CloudBaseLight(direction, meanDistance, cloudBase, sky, cloudOpacity);
	// Rain falls only out of cloud, so under thin cloud or a gap the curtain thins away instead of standing against the sky
	alpha *= smoothstep(0.0, RainCurtains::CloudCover, cloudOpacity);
	// Lit by the same light as the scene around it, the shaft never outshines it: at night a moonlit cloud's colour
	// would otherwise make it glow against the dark haze
	const float cloudLuminance = Color::RGBToLuminance(cloud);
	const float ambientLuminance = RainCurtains::AmbientCap * Color::RGBToLuminance(Raindrop::SkyLight(float3(0.0, 0.0, 1.0)));
	cloud *= min(1.0, ambientLuminance / max(cloudLuminance, 1e-6));
#		if defined(PHYSICAL_SKY)
	// A bolt lights the rain itself, so its light comes after the cap: at night a curtain shows only in the flash. The
	// rain scatters it like a matte surface, the bolt's illuminance over pi, and nearer bolts light it more
	const float3 curtainPosition = direction * (meanDistance / max(length(direction.xy) * GAME_UNIT_TO_M, 1e-6)) + FrameBuffer::CameraPosAdjust.xyz;
	cloud += Lightning::Incident(curtainPosition) * (1.0 / Math::PI);
#		endif
	// Rising into the cloud, its light turns to the cloud's own, so what is left of a curtain up there melts into the
	// cloud rather than banding across it
	const float height = direction.z * meanDistance / max(length(direction.xy), 1e-6);  // m above the camera
	const float intoCloud = smoothstep(cloudBase * (1.0 - RainCurtains::CloudFade), cloudBase, height);
	float3 color = ColorManagement::LinearToScene(cloud * lerp(RainCurtains::ShaftShade, 1.0, intoCloud));
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	// Seen through the open haze in front of it, at the sheets' mean distance. Rising into the cloud, the haze reaches out
	// to where the sky's own ends, so the top takes the haze the clouds behind it do. Only the air's: the screen's clouds,
	// laid over the sky but not over terrain, would bury a curtain against the sky and leave it bare in front of the
	// hills, cutting it along every ridge line
	if (SharedData::PostWaterComposite) {
		const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);
		const float curtainReach = meanDistance / max(length(direction.xy) * GAME_UNIT_TO_M, 1e-6);  // game units along the ray
		const float skyReach = ViewAtmosphere::Enabled() ? max(ViewAtmosphere::Data[0].grids[2].depth.y, curtainReach) : curtainReach;
		const ViewAtmosphere::Medium medium = ViewMedium::SampleHeightMedium(direction * lerp(curtainReach, skyReach, intoCloud), uv, SampSourceTexture);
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
