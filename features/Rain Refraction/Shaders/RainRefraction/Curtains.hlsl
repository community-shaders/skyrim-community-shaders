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
	static const float Far = 1200.0;  // m, horizontal: past this the weather's fog hides them
	static const uint Samples = 8;    // Gust readings along each ray, even in log distance, jittered per pixel and frame
	static const float Scale = 4.0;   // Full-resolution pixels per traced pixel, each way. Mirrors RainRefraction::kCurtainScale
	// A sheet holds the rain its gust swept out of a few hundred metres of air into a band a few dozen thick, so it is a
	// shaft of rain many times heavier than the weather's
	static const float Gathering = 10.0;  // Times the weather's rain a sheet's core holds
	// Only the strongest gusts gather a curtain that shows from afar: a few of the sheets felt close by
	static const float Chance = 0.25;  // Share of the squares whose sheet is a curtain; a subset of Raindrop::GustChance
	static const float Erosion = 1.0;  // How far a curtain's trailing side frays into streamers
	// Rain falls out of the cloud base, so a curtain thins as it rises into the cloud and its light turns to the cloud's;
	// looking steeply up, one looks up a curtain end on into the cloud, where it shows no shape, so they also fade towards
	// the zenith
	static const float CloudBase = 500.0;       // m above the camera
	static const float CloudFade = 0.6;         // Share of the height below the cloud base over which a curtain melts into it
	static const float ZenithFadeStart = 0.45;  // Sine of the elevation at which the curtains start fading
	static const float ZenithFadeEnd = 0.8;     // ... and are gone
	// Close by one stands inside the rain a sheet gathers rather than looking at it, so curtains build up with distance
	static const float NearFade = 200.0;  // m, horizontal: where a sheet shows at full strength
	// A curtain hangs in the shadow of the storm cloud that feeds it, so the light in it is dimmer and greyer than the open
	// sky's. The haze in front of it is the open air's, so near curtains stand as grey columns and far ones fade into it.
	static const float ShaftShade = 0.7;  // Share of the sky's light a curtain's rain scatters
	static const float ShaftGrey = 0.75;  // Share of the sky's colour a curtain's light loses
	// Each traced frame is blended into the last, reprojected, so the per-pixel jitter of the readings averages out. Only
	// coverage and distance carry over; the light is worked out fresh each frame, so a lightning flash lights the curtains
	// on the frame it strikes and leaves them with it
	static const float HistoryWeight = 0.9;
	static const float HistoryDistance = 200.0;  // m: where a ray with no sheet on it reprojects from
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
	const float farEnd = min(isfinite(sceneDistance) ? sceneDistance : RainCurtains::Far, RainCurtains::Far);
	if (farEnd <= RainCurtains::Near)
		return 0.0;
	const float metresToRay = 1.0 / (horizontal * GAME_UNIT_TO_M);  // Scales direction to the point at a horizontal distance in m

	// The rain the sheets gather beyond the rain's mean, summed through the stretch of the ray in front of the scene.
	// Readings are spaced evenly in log distance, closer together near the camera where a sheet spans more of the view;
	// each stands for a stretch as long as its distance times the log step.
	const float logSpan = log(farEnd / RainCurtains::Near) / RainCurtains::Samples;
	const float jitter = Random::InterleavedGradientNoise(input.Position.xy, SharedData::FrameCount);
	float gathered = 0.0;
	float gatheredDistance = 0.0;
	[unroll] for (uint i = 0; i < RainCurtains::Samples; ++i)
	{
		const float along = RainCurtains::Near * exp((i + jitter) * logSpan);
		const float3 position = direction * (along * metresToRay);
		const float height = position.z * GAME_UNIT_TO_M;
		const float belowCloud = smoothstep(0.0, 1.0, saturate((RainCurtains::CloudBase - height) / (RainCurtains::CloudFade * RainCurtains::CloudBase)));
		if (belowCloud <= 0.0)
			break;
		const float sheet = max(Raindrop::Gust(position, RainCurtains::Chance, RainCurtains::Erosion) - 1.0, 0.0) * Raindrop::GustFibres(position) * belowCloud * smoothstep(RainCurtains::Near, RainCurtains::NearFade, along) * along * logSpan;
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
	const float2 curtains = TexCurtains.Sample(SampCurtains, input.Position.xy / (RainCurtains::Scale * tracedSize));
	const float alpha = saturate(curtains.x);
	if (alpha <= 1e-4)
		discard;
	const float3 direction = normalize(scene);

	// The storm's light in the shaft: a sub-pixel drop passes on the light from behind it, plus a faint reflection of the
	// light around it, dimmed and greyed by the cloud overhead
	const float3 sky = Raindrop::SkyLight(direction) * Raindrop::MeanTransmittance + Raindrop::SkyLight(-direction) * Raindrop::MeanReflectance;
	const float3 shaft = RainCurtains::ShaftShade * lerp(sky, Color::RGBToLuminance(sky), RainCurtains::ShaftGrey);
	// Rising into the cloud, its light turns to the sky's behind it, so what is left of a curtain up there melts into the
	// cloud rather than banding across it
	const float meanDistance = curtains.y / alpha;
	const float height = direction.z * meanDistance / max(length(direction.xy), 1e-6);  // m above the camera
	const float intoCloud = smoothstep(RainCurtains::CloudBase * (1.0 - RainCurtains::CloudFade), RainCurtains::CloudBase, height);
	float3 color = ColorManagement::LinearToScene(lerp(shaft, Raindrop::SkyLight(direction), intoCloud));
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	// Seen through the open haze in front of it, at the sheets' mean distance
	if (SharedData::PostWaterComposite) {
		const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(direction * (meanDistance / max(length(direction.xy) * GAME_UNIT_TO_M, 1e-6)), uv, SampSourceTexture);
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
