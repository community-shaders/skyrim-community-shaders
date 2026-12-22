// Rain shells: camera-centred cylinders holding the drops beyond the engine's rain volume, which is too small to hold them.
// Drawn right after the rain, with its targets, depth and precipitation occlusion still bound. One cone is drawn, the
// nearest shell's; the pixel shader finds every shell along its ray and blends them far to near.
// SHELL_FIELDS first draws, at quarter resolution, what each pixel's shells take only from its view direction and which
// changes over tens of metres: the fog and atmosphere in front of each shell and the far shell's gust, for the whole
// stretch and, where the scene cuts it short, for stretches ending at evenly spaced distances.
// On the render graph the fields are a dispatch (CSHADER), and the shells have no depth attachment: they test the depth they read.

#include "RealRain/RainOrg.hlsli"
#ifdef SHELL_FIELDS
#	define RAIN_LAYERS_RESOURCES(X)                   \
		X(SHARED, ConstantBuffer, Shared, 0)           \
		X(SAMPLER, SamplerState, SampSourceTexture, 0) \
		X(LATCH, RainSkyTable, RainSky, 0)             \
		X(LATCH, RainPassValues, RainPass, 1)          \
		X(SRV, Texture2D<float>, TexSceneDepth, 4)     \
		X(UAV, RWTexture2DArray<float4>, ShellFieldsRW, 0)
#else
#	define RAIN_LAYERS_RESOURCES(X)                                   \
		X(SHARED, ConstantBuffer, Shared, 0)                           \
		X(SAMPLER, SamplerState, SampSourceTexture, 0)                 \
		X(LATCH, RainSkyTable, RainSky, 0)                             \
		X(LATCH, RainPassValues, RainPass, 1)                          \
		X(SRV, Texture2D<float>, TexSceneDepth, 4)                     \
		X(SRV, Texture2D<float4>, TexPrecipitationOcclusionTexture, 2) \
		X(SRV, Texture2D<float4>, TexUnderwaterMask, 3)                \
		X(SRV, Texture2DArray<float4>, TexShellFields, 5)              \
		X(SRV, Texture2D<float4>, TexDropSkyLight, 7)                  \
		X(SRV, Texture2D<float>, TexZenithDepth, 8)
#endif
#if defined(RAIN_ORG)
ORG_PUSH_BLOCK(RAIN_LAYERS_RESOURCES(ORG_HANDLE))
RAIN_ORG_HEADER_RESOURCES
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "RealRain/Raindrop.hlsli"

namespace RainLayers
{
	static const uint ShellCount = 2;
	static const uint Segments = 64;  // Sides of the drawn cone. Mirrors RealRain::kLayerSegments
	// A shell's cone runs from a ring below the horizon to an apex above the camera, so it covers the zenith. The drops
	// are placed on the cylinder of the shell's radius whatever surface is drawn
	static const float HalfHeight = 3.0;   // Ring depth below the camera, in shell radii: about 70 degrees down
	static const float ApexHeight = 20.0;  // Apex height above the camera, in shell radii
	// m: each shell holds the drops between two edges and is drawn at their geometric mean. Inside the first edge the
	// engine's drops cover it (their volume reaches ~9 m); past the last, the curtains (Curtains.hlsl)
	static const float Edges[ShellCount + 1] = { 7.0, 16.0, 40.0 };
	// Drop size classes, mm. Each falls at its own speed, so each has its own slant
	static const uint ClassCount = 3;
	static const float ClassEdges[ClassCount + 1] = { 0.5, 1.0, 2.0, 5.0 };  // Mirrors kShellClassEdges in RealRain.cpp
	// The far shell draws its smallest class only as haze. Streak coverage is sized by eye acuity, not by pixels: at its
	// ~25 m a 0.5-1 mm drop covers about 0.35% of a pixel at the default motion stretch, at any resolution, and at most
	// about 1% (4K, short streaks)
	static const uint FarHazeClasses = 1;
	// Each shell and class rotates its columns by its own random turn, so layers never line up: pcg3d(uint3(layer,
	// 0x27D4EB2F, 0x165667B1)).x >> 8 over 2^24, for layer = shell * ClassCount + class
	static const float LayerTurns[2 * ClassCount] = { 741880 / 16777216.0, 7462733 / 16777216.0, 8421847 / 16777216.0,
		14840981 / 16777216.0, 13344297 / 16777216.0, 4540498 / 16777216.0 };
	// Drops sit in columns around the camera, one drop per cell of height. Columns are sized by angle so the pattern is the
	// same at any resolution or FOV; they merge in pairs only when a pixel is wider than a column
	static const float ColumnCount = 4096.0;  // ~1.5 pixels each at 1080p
	// Looking up, the columns pinch together, so the streaks fade into the shell's even haze
	static const float UpFadeStart = 0.57;  // sin(35 degrees)
	static const float UpFadeEnd = 0.93;    // sin(68 degrees)
	// Past the streak fade only the haze is drawn, which reads the gusts and occlusion at the height of the fade's end
	static const float MinHorizontal = sqrt(1.0 - UpFadeEnd * UpFadeEnd);
	// Cover is tested at this many points along the stretch of ray each shell draws, so rain stops under an arch or eave
	// even where the shell itself lies out in the open past it
	static const uint CoverSamples = 4;
	// Full-resolution pixels per shell field pixel, each way. Mirrors RealRain::kShellFieldScale
	static const float FieldScale = 4.0;
	// The fields hold the far shell's gust for its stretch ending at Edges[1] + k * GustEndSpacing, k = 0 to 3: k = 0 to 2
	// in the alpha of slices 1 to 3, k = 3 (the whole stretch) in slice 0's. Blocks with no scene inside the stretch skip
	// k = 0 to 2 and store NoGust there
	static const float GustEndSpacing = (Edges[2] - Edges[1]) / 3.0;
	static const float NoGust = -1.0;

	// The nearest shell also draws the veil from the camera out, so it's drawn just in front of the camera
	static const float NearVeilStart = 0.5;  // m
	static const float StreakFadeIn = 2.0;   // m past the inner edge over which the nearest shell's streaks fade in
	// Real s: each drop's column is where its path crossed the height it fell from this long ago. Drops below that height
	// take their path from the motion history; drops above are predicted from the eased velocity. Longer makes more of
	// the view exact but shifts the ring off-centre by speed times this at eye height
	static const float AnchorTime = 1.0;
	// Most the ring may shift at eye height, in shell radii. Running into the wind can shift it further than its radius,
	// which leaves the camera outside the shell with rays that miss it
	static const float MaxAnchorShift = 0.4;
	static const float SlopeWindow = 0.25;    // Half-width in real seconds of the window the drift rate is averaged over. Mirrors RealRain::kSlopeWindow
	static const uint DriftTableSize = 2080;  // Mirrors RealRain::kDriftTableSize
	static const uint DriftNewestEntry = 16;  // Entry at the newest history sample, a window after entry 1

	float DrawnEdge(uint shell)
	{
		return shell == 0 ? NearVeilStart : Edges[shell];
	}

	float ShellRadius(uint shell)
	{
		return sqrt(Edges[shell] * Edges[shell + 1]) / GAME_UNIT_TO_M;
	}
}

#ifdef SHELL_FIELDS
struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};
#else
struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float3 CameraPosition: TEXCOORD0;  // Camera-relative world position on the cylinder
#	if !defined(RAIN_ORG)
	nointerpolation float4 Occlusion0: TEXCOORD1;
	nointerpolation float4 Occlusion1: TEXCOORD2;
	nointerpolation float4 Occlusion2: TEXCOORD3;
	nointerpolation float4 Occlusion3: TEXCOORD4;
	nointerpolation float CubeSize: TEXCOORD5;
#	endif
};
#endif

#if defined(VSHADER) && defined(SHELL_FIELDS)
// One triangle over the whole target
VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	VS_OUTPUT vsout;
	const float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
	vsout.Position = float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	return vsout;
}
#elif defined(VSHADER)
#	if !defined(RAIN_ORG)
// The rain draw's geometry buffer, still bound; its transforms map into the precipitation occlusion texture
cbuffer PerGeometry : register(b2)
{
	row_major float4x4 WorldViewProj;
	row_major float4x4 WorldView;
	row_major float4x4 PrecipitationOcclusionWorldViewProj;
	float4 fVars0;
	float4 fVars1;
	float4 fVars2;  // x: rain volume cube size
}

/** @brief Inverse of an affine transform used as mul(m, v). */
float4x4 InverseAffine(float4x4 m)
{
	const float3 r0 = m[0].xyz, r1 = m[1].xyz, r2 = m[2].xyz;
	const float3 c0 = cross(r1, r2), c1 = cross(r2, r0), c2 = cross(r0, r1);
	const float3x3 inverse = transpose(float3x3(c0, c1, c2)) / dot(r0, c0);
	const float3 translation = -mul(inverse, float3(m[0].w, m[1].w, m[2].w));
	return float4x4(float4(inverse[0], translation.x), float4(inverse[1], translation.y), float4(inverse[2], translation.z), float4(0, 0, 0, 1));
}
#	endif

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	static const uint2 Corners[6] = { uint2(0, 0), uint2(1, 0), uint2(0, 1), uint2(1, 0), uint2(1, 1), uint2(0, 1) };
	// The nearest shell's cone, which reaches furthest down; the pixel shader finds every shell along its ray
	static const uint shell = 0;
	const uint2 corner = Corners[vertexID % 6];
	const float angle = (vertexID / 6 + corner.x) * Math::TAU / RainLayers::Segments;
	// The ring is at the inner edge and the cone only comes closer above it, so the depth test passes wherever any of the
	// shell's drops are in front of the scene
	const float radius = RainLayers::DrawnEdge(shell) / GAME_UNIT_TO_M;
	const float3 position = corner.y ? float3(0.0, 0.0, RainLayers::ApexHeight * RainLayers::ShellRadius(shell)) :
	                                   float3(cos(angle) * radius, sin(angle) * radius, -RainLayers::HalfHeight * RainLayers::ShellRadius(shell));

	VS_OUTPUT vsout;
	vsout.Position = mul(FrameBuffer::CameraViewProj, float4(position, 1.0));
	vsout.CameraPosition = position;
#	if !defined(RAIN_ORG)
	// Camera-relative world -> rain volume model space -> occlusion texture
	const float4x4 occlusion = mul(PrecipitationOcclusionWorldViewProj, mul(InverseAffine(WorldView), FrameBuffer::CameraView));
	vsout.Occlusion0 = occlusion[0];
	vsout.Occlusion1 = occlusion[1];
	vsout.Occlusion2 = occlusion[2];
	vsout.Occlusion3 = occlusion[3];
	vsout.CubeSize = fVars2.x;
#	endif
	return vsout;
}
#endif

#if defined(PSHADER) || defined(CSHADER)
#	if defined(RAIN_ORG)
RAIN_LAYERS_RESOURCES(ORG_RAIN_RESOURCE)
#		define SampUnderwaterMask SampSourceTexture
#		define SampShellFields SampSourceTexture
static float3 TextureSize = float3(RainPass.OcclusionSize, SharedData::BufferDim.zw);
// The drift table follows the pass values in the latch
#		define DRIFT_ENTRY(i) OrgLatch_RainPass.Load<float4>(OrgOffset_RainPass + RAIN_DRIFT_TABLE_OFFSET + (i) * 16u)
#	else
SamplerState SampSourceTexture : register(s0);
SamplerState SampUnderwaterMask : register(s3);
Texture2D<float4> TexPrecipitationOcclusionTexture : register(t2);
Texture2D<float4> TexUnderwaterMask : register(t3);
Texture2D<float> TexSceneDepth : register(t4);       // Depth including water
StructuredBuffer<float4> DriftTable : register(t6);  // RealRain::UpdateDriftTable; read through DriftAt
#		define DRIFT_ENTRY(i) DriftTable[i]
Texture2D<float4> TexDropSkyLight : register(t7);    // Raindrop::DropSkyLight's table
// Skylighting's top-down capture: the topmost occluder's depth over a much wider area than the precipitation occlusion
// map. Valid while SharedData::skylightingSettings.ZenithValid; RealRain binds it for the shells
Texture2D<float> TexZenithDepth : register(t8);
// The shell fields (SHELL_FIELDS), drawn by RealRain::DrawShellFields. Slice 2 * shell: transmittance of the fog and
// atmosphere in front of that shell (rgb); slice 2 * shell + 1: their light (rgb). Alpha: the far shell's gust over
// shortened stretches (see RainLayers::GustEndSpacing), slice 0's over its whole stretch
Texture2DArray<float4> TexShellFields : register(t5);
SamplerState SampShellFields : register(s4);  // Linear clamp

cbuffer PerGeometry : register(b2)
{
	float ColorScale : packoffset(c0);
	float3 TextureSize : packoffset(c1);
};
#		if defined(SHELL_FIELDS) && defined(CSHADER)
RWTexture2DArray<float4> ShellFieldsRW : register(u0);
#		endif
#	endif

#	define LinearSampler SampSourceTexture
#	define SampColorSampler SampSourceTexture
#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
#		if defined(PHYSICAL_SKY)
#			include "PhysicalSky/Common.hlsli"
#		endif
#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif
#		include "Common/ViewMedium.hlsli"
#	endif
#	include "RealRain/DropLight.hlsli"

#	ifndef SHELL_FIELDS
/**
 * @brief The drops' horizontal travel relative to the camera over the last tau real seconds (xy), and its rate averaged
 * over SlopeWindow either side of tau (zw), game units. Earlier than a window ahead of now, both come from the given
 * velocity.
 */
float4 DriftAt(float tau, float2 predicted)
{
	if (tau <= -RainLayers::SlopeWindow)
		return float4(predicted * tau, predicted);
	const float4 history = SharedData::realRainSettings.MotionHistory;
	const float since = max(history.x, 1e-4);  // Real s from now to the newest sample
	const float rate = max(history.y, 1e-3);
	// Entry 0 is a window ahead of now, 1 a window before the newest sample; from there entries are half a sample apart
	const float index = tau < since - RainLayers::SlopeWindow ? (tau + RainLayers::SlopeWindow) / since : 1.0 + (tau - since + RainLayers::SlopeWindow) * 2.0 * rate;
	const uint i = uint(index);
	float4 drift = index >= RainLayers::DriftTableSize - 1 ? DRIFT_ENTRY(RainLayers::DriftTableSize - 1) : lerp(DRIFT_ENTRY(i), DRIFT_ENTRY(i + 1), index - i);
	// The travel bends at now, between entries: up to the newest sample it is one straight segment either side
	if (tau < since)
		drift.xy = tau <= 0.0 ? predicted * tau : DRIFT_ENTRY(RainLayers::DriftNewestEntry).xy * (tau / since);
	return drift;
}

/**
 * @brief A cell row's random brick offset in [0, 1), per shell and size class. The PCG hash (Jarzynski and Olano 2020):
 * one LCG step and Random::pcg's output permutation, two multiplies where pcg3d takes six. The LCG step mixes the
 * sequential row numbers, which the permutation alone would turn into nearly regular offsets.
 */
float RowStagger(uint cellIndex, uint layer)
{
	// Layers number below 8, so the row and layer pack into one seed with a shift
	uint state = (cellIndex << 3 | layer) * 747796405u + 2891336453u;
	return (Random::pcg(state) >> 8) / 16777216.0;
}

#	endif

/** @brief Where a ray meets a shell's cylinder, camera-relative; looking up, held at the height where the streaks have faded. */
float3 ShellHit(uint shell, float3 direction, float horizontal)
{
	return direction * (RainLayers::ShellRadius(shell) / max(horizontal, RainLayers::MinHorizontal));
}

#	ifndef SHELL_FIELDS
/**
 * @brief Share of a stretch of ray out in the rain: not under cover or underwater, as for the engine's drops. Tested at
 * RainLayers::CoverSamples points, jittered per pixel so cover edges dither rather than step.
 *
 * With Skylighting, its top-down capture tests every point: it covers about 29 m around the camera, the engine's
 * precipitation occlusion map included, so one map serves the whole stretch. Points past it are open sky.
 *
 * Without it, the precipitation occlusion map tests them. It only covers a box a few metres around the camera, sized for
 * the engine's rain, and the shells reach past it: a load there returns 0, which would read as cover and cut the shell
 * along the box's edge. A point outside is either taken as open sky, or tested at the box's edge at its own height,
 * which carries cover the ray is under where it leaves the box (an arch, an eave) out past it.
 * @param occlusionTransform Camera-relative world to the precipitation occlusion map.
 * @param near, far The stretch, m of horizontal distance along the ray.
 * @param jitter Per-pixel offset of the samples, [0, 1).
 * @param clampToMap Without Skylighting, test points outside the map at its edge, instead of taking them as open sky.
 */
float OpenShare(float4x4 occlusionTransform, float3 direction, float horizontal, float near, float far, float jitter, float underwater, bool clampToMap)
{
	const float metresToRay = 1.0 / (max(horizontal, RainLayers::MinHorizontal) * GAME_UNIT_TO_M);  // Ray length per m, as ShellHit
	const float3 nearPoint = direction * (near * metresToRay);
	const float3 farPoint = direction * (far * metresToRay);
	float open = 0.0;
	// The same for every pixel in a frame, so the two paths never diverge. Both maps are orthographic, so the stretch's
	// ends map to them once and the samples lerp between them
	[branch] if (SharedData::skylightingSettings.ZenithValid)
	{
		// Rendered up to ZENITH_INTERVAL frames ago: points shift by the eye's movement since, as in
		// Skylighting::ZenithProject
		const float3 shift = SharedData::skylightingSettings.ZenithOffset;
		const float3 zenithNear = mul(SharedData::skylightingSettings.ZenithViewProj, float4(nearPoint + shift, 1.0)).xyz;
		const float3 zenithFar = mul(SharedData::skylightingSettings.ZenithViewProj, float4(farPoint + shift, 1.0)).xyz;
		float2 zenithSize;
		TexZenithDepth.GetDimensions(zenithSize.x, zenithSize.y);
		[unroll] for (uint sample = 0; sample < RainLayers::CoverSamples; ++sample)
		{
			const float3 zenithCoord = lerp(zenithNear, zenithFar, (sample + jitter) / RainLayers::CoverSamples);
			const float2 zenithUV = float2(zenithCoord.x, -zenithCoord.y) * 0.5 + 0.5;
			const bool inZenith = all(zenithUV > 0.0 && zenithUV < 1.0) && zenithCoord.z > 0.0 && zenithCoord.z < 1.0;
			// Open while no occluder lies above the point, as the engine map's test; depth grows downwards
			const float occlusion = inZenith ? TexZenithDepth.Load(int3(zenithUV * zenithSize, 0)) - zenithCoord.z : 1.0;
			open += occlusion - underwater >= 0.0 ? 1.0 : 0.0;
		}
	}
	else
	{
		const float4 nearCoord = mul(occlusionTransform, float4(nearPoint, 1.0));
		const float4 farCoord = mul(occlusionTransform, float4(farPoint, 1.0));
		// Clamped half a texel inside, so the load stays on the map's outermost texels
		const float edge = 1.0 - 1.0 / TextureSize.x;
		[unroll] for (uint sample = 0; sample < RainLayers::CoverSamples; ++sample)
		{
			float4 occlusionCoord = lerp(nearCoord, farCoord, (sample + jitter) / RainLayers::CoverSamples);
			occlusionCoord.y = -occlusionCoord.y;
			const bool inOcclusionMap = all(abs(occlusionCoord.xy) < 1.0);
			const float2 occlusionUV = (clamp(occlusionCoord.xy, -edge, edge) * 0.5 + 0.5) * TextureSize.x;
			const float occlusion = inOcclusionMap || clampToMap ? -occlusionCoord.z + TexPrecipitationOcclusionTexture.Load(int3(occlusionUV, 0)).x : 1.0;
			open += occlusion - underwater >= 0.0 ? 1.0 : 0.0;
		}
	}
	return open / RainLayers::CoverSamples;
}

#	endif

/**
 * @brief Gust density averaged over the stretch of ray a shell's rain fills, from veilNear to veilFar (m, horizontal),
 * so sheets sit at their real distance and ground in front hides them: read at the stretch's middle, each sheet spread
 * over its crossing of the stretch.
 */
float StretchGust(float3 direction, float horizontal, float veilNear, float veilFar)
{
	const float3 middle = direction * (0.5 * (veilNear + veilFar) / (max(horizontal, RainLayers::MinHorizontal) * GAME_UNIT_TO_M));
	return Raindrop::Gust(middle, Raindrop::GustChance, 0.0, veilFar - veilNear, 1.0, 0.0, direction.xy);
}

#	ifdef SHELL_FIELDS
struct PS_OUTPUT
{
	float4 NearTransmittance: SV_Target0;  // a: the far shell's gust
	float4 NearLuminance: SV_Target1;
	float4 FarTransmittance: SV_Target2;
	float4 FarLuminance: SV_Target3;
};

PS_OUTPUT ShellFields(float2 position)
{
	// The ray through the middle of the full-resolution pixels this one stands for
	const float2 pixel = position * RainLayers::FieldScale;
	const float2 screenUV = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(pixel * SharedData::BufferDim.zw);
	const float4 onRay = mul(FrameBuffer::CameraViewProjInverse, float4(2.0 * float2(screenUV.x, 1.0 - screenUV.y) - 1.0, 0.5, 1.0));
	const float3 direction = normalize(onRay.xyz / onRay.w);
	const float horizontal = length(direction.xy);

	PS_OUTPUT psout;
	const uint farShell = RainLayers::ShellCount - 1;
	const float veilNear = RainLayers::Edges[farShell];
	psout.NearTransmittance = float4(1.0, 1.0, 1.0, StretchGust(direction, horizontal, veilNear, RainLayers::Edges[farShell + 1]));
	psout.NearLuminance = float4(0.0, 0.0, 0.0, RainLayers::NoGust);
	psout.FarTransmittance = float4(1.0, 1.0, 1.0, RainLayers::NoGust);
	psout.FarLuminance = float4(0.0, 0.0, 0.0, RainLayers::NoGust);

	// The shortened stretches only where this block's scene ends inside the far shell. The block's nearest and farthest
	// depths, taken along its middle ray, bound its scene's horizontal distance; the margin covers its rays' spread
	float2 depthSize;
	TexSceneDepth.GetDimensions(depthSize.x, depthSize.y);
	const float2 blockCorner = floor(position) * RainLayers::FieldScale;
	float nearestDepth = 1.0, farthestDepth = 0.0;
	[unroll] for (uint quad = 0; quad < 4; ++quad)
	{
		const float2 quadCentre = blockCorner + float2(quad & 1, quad >> 1) * 2.0 + 1.0;
		const float4 depths = TexSceneDepth.Gather(SampShellFields, quadCentre / depthSize);
		nearestDepth = min(nearestDepth, min(min(depths.x, depths.y), min(depths.z, depths.w)));
		farthestDepth = max(farthestDepth, max(max(depths.x, depths.y), max(depths.z, depths.w)));
	}
	const float2 clip = 2.0 * float2(screenUV.x, 1.0 - screenUV.y) - 1.0;
	const float4 nearestPoint = mul(FrameBuffer::CameraViewProjInverse, float4(clip, nearestDepth, 1.0));
	const float4 farthestPoint = mul(FrameBuffer::CameraViewProjInverse, float4(clip, farthestDepth, 1.0));
	const float nearestDistance = length(nearestPoint.xy / nearestPoint.w) * GAME_UNIT_TO_M;  // m, horizontal
	const float farthestDistance = farthestDepth >= 1.0 - 1e-6 ? 1e6 : length(farthestPoint.xy / farthestPoint.w) * GAME_UNIT_TO_M;
	[branch] if (min(nearestDistance, farthestDistance) < 1.05 * RainLayers::Edges[farShell + 1] && max(nearestDistance, farthestDistance) > 0.95 * veilNear)
	{
		psout.NearLuminance.a = StretchGust(direction, horizontal, veilNear, veilNear);
		psout.FarTransmittance.a = StretchGust(direction, horizontal, veilNear, veilNear + RainLayers::GustEndSpacing);
		psout.FarLuminance.a = StretchGust(direction, horizontal, veilNear, veilNear + 2.0 * RainLayers::GustEndSpacing);
	}
#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (SharedData::PostWaterComposite) {
		const ViewAtmosphere::Medium nearMedium = ViewMedium::SampleViewMedium(ShellHit(0, direction, horizontal), screenUV, SampSourceTexture);
		const ViewAtmosphere::Medium farMedium = ViewMedium::SampleViewMedium(ShellHit(farShell, direction, horizontal), screenUV, SampSourceTexture);
		psout.NearTransmittance.rgb = nearMedium.transmittance;
		psout.NearLuminance.rgb = nearMedium.luminance;
		psout.FarTransmittance.rgb = farMedium.transmittance;
		psout.FarLuminance.rgb = farMedium.luminance;
	}
#		endif
	return psout;
}

#		ifdef CSHADER
[numthreads(8, 8, 1)] void main(uint2 texel : SV_DispatchThreadID) {
	const PS_OUTPUT fields = ShellFields(float2(texel) + 0.5);
	ShellFieldsRW[uint3(texel, 0)] = fields.NearTransmittance;
	ShellFieldsRW[uint3(texel, 1)] = fields.NearLuminance;
	ShellFieldsRW[uint3(texel, 2)] = fields.FarTransmittance;
	ShellFieldsRW[uint3(texel, 3)] = fields.FarLuminance;
}
#		else
PS_OUTPUT main(VS_OUTPUT input)
{
	return ShellFields(input.Position.xy);
}
#		endif
#	else

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

/**
 * @brief The far shell's gust over its stretch cut short at veilFar (m), from the gusts the shell fields hold for evenly
 * spaced stretch ends, linear between them. Filtered by hand from gathers, so a tap whose block skipped them is caught
 * rather than blended in.
 * @param fieldsSize The shell fields' size, texels.
 * @return The gust, or a negative value where the fields don't hold it here.
 */
float FieldsStretchGust(float2 fieldsUV, float2 fieldsSize, float veilFar)
{
	const float end = clamp((veilFar - RainLayers::Edges[1]) / RainLayers::GustEndSpacing, 0.0, 3.0);  // In end spacings
	const uint segment = min(uint(end), 2u);
	// Stretch end k is in slice k + 1, except the whole stretch (k = 3) in slice 0
	const float lowerSlice = float(segment + 1);
	const float upperSlice = segment == 2 ? 0.0 : float(segment + 2);
	const float2 texel = fieldsUV * fieldsSize - 0.5;
	const float2 weight = frac(texel);
	const float2 gatherUV = (floor(texel) + 1.0) / fieldsSize;
	// Gather order: x (0, 1), y (1, 1), z (1, 0), w (0, 0)
	const float4 lower = TexShellFields.GatherAlpha(SampShellFields, float3(gatherUV, lowerSlice));
	const float4 upper = TexShellFields.GatherAlpha(SampShellFields, float3(gatherUV, upperSlice));
	if (any(min(lower, upper) < 0.0))
		return RainLayers::NoGust;
	const float4 taps = lerp(lower, upper, end - float(segment));
	return lerp(lerp(taps.w, taps.z, weight.x), lerp(taps.x, taps.y, weight.x), weight.y);
}

PS_OUTPUT main(VS_OUTPUT input)
{
	const float3 direction = normalize(input.CameraPosition);
	const float horizontal = length(direction.xy);
	const float upFade = 1.0 - smoothstep(RainLayers::UpFadeStart, RainLayers::UpFadeEnd, direction.z);  // Streaks' share
#		if defined(RAIN_ORG)
	const float4x4 occlusionTransform = float4x4(RainPass.Occlusion[0], RainPass.Occlusion[1], RainPass.Occlusion[2], RainPass.Occlusion[3]);
	const float cubeSize = RainPass.CubeSize;
#		else
	const float4x4 occlusionTransform = float4x4(input.Occlusion0, input.Occlusion1, input.Occlusion2, input.Occlusion3);
	const float cubeSize = input.CubeSize;
#		endif
	const float underwater = TexUnderwaterMask.Sample(SampUnderwaterMask, TextureSize.yz * input.Position.xy).x;
	// Fully underwater pixels take no rain, as for the curtains. The cover test can't exclude them past the occlusion
	// map, where points count as open sky
	if (underwater >= 1.0)
		discard;
	const float coverJitter = Random::InterleavedGradientNoise(input.Position.xy);  // Offsets the cover samples (see the shell loop)

	// The scene's horizontal distance along the ray, scaled from the drawn point's by the ratio of view depths.
	// Sky is taken as unbounded: near the zenith the drawn point is almost overhead, and scaling its tiny horizontal
	// distance would put the sky right next to the camera
	const float rawDepth = TexSceneDepth.Load(int3(input.Position.xy, 0));
#		if defined(RAIN_ORG)
	// The depth test. D3D11 attaches the depth
	if (input.Position.z >= rawDepth)
		discard;
#		endif
	const float drawnDistance = length(input.CameraPosition.xy) * GAME_UNIT_TO_M;  // m, horizontal
	const bool sky = rawDepth >= 1.0 - 1e-6;
	const float sceneDistance = sky ? 1e6 : drawnDistance * SharedData::GetScreenDepth(rawDepth) / input.Position.w;  // m, horizontal

	const float4 dropVelocity = SharedData::realRainSettings.DropVelocity;  // game units per second
	if (dropVelocity.w <= 0.0)
		discard;
	const float fallPhase = SharedData::realRainSettings.FallPhase;
	const float exposure = Raindrop::ShutterTime * SharedData::realRainSettings.MotionStretch;

	const float renderHeight = SharedData::BufferDim.y * FrameBuffer::DynamicResolutionParams1.y;
	const float pixelAngle = 2.0 / (abs(FrameBuffer::CameraProj[1][1]) * renderHeight);
	// Same column count on every shell; a power-of-two division keeps it a whole number around the cylinder, so a column
	// index wraps around it with a mask
	const uint columnMerges = uint(min(max(ceil(log2(pixelAngle * RainLayers::ColumnCount / Math::TAU)), 0.0), 12.0));
	const uint wholeColumnCount = uint(RainLayers::ColumnCount) >> columnMerges;
	const uint columnMask = wholeColumnCount - 1u;
	const float columnCount = float(wholeColumnCount);

	// Current drop motion relative to the camera: wind drift plus gust push, minus the eased camera velocity. Shapes the
	// streaks and predicts the drops above the anchor height
	const float2 drift = dropVelocity.xy + SharedData::realRainSettings.GustPush.zw - SharedData::realRainSettings.CameraVelocity.xy;

	const float shellDensity = SharedData::realRainSettings.ShellDensity;        // Thins the drops
	const float shellVisibility = SharedData::realRainSettings.ShellVisibility;  // Scales each streak; 1 is physical

	// The size classes' statistics depend only on the rain rate and storminess, so the CPU works them out once a frame
	const float diameterRate = SharedData::realRainSettings.ShellRain.x;
	const float crossSection = SharedData::realRainSettings.ShellRain.y;  // All classes, m^2 per m^3
	const float inverseDiameterRate = 1.0 / diameterRate;

	// Sub-pixel drop colour: light transmitted from behind plus a little reflected from in front, from the drop sky table
	const float3 backgroundLight = Raindrop::DropSkyLight(TexDropSkyLight, direction);
	float3 fieldsSize;
	TexShellFields.GetDimensions(fieldsSize.x, fieldsSize.y, fieldsSize.z);
	const float2 fieldsUV = input.Position.xy / (RainLayers::FieldScale * fieldsSize.xy);
	const float4 nearFields = TexShellFields.SampleLevel(SampShellFields, float3(fieldsUV, 0.0), 0);

	// All shells in one draw, far to near, each blended over the ones behind it as separate draws would be. Kept
	// premultiplied by coverage
	float3 sceneColor = 0.0;
	float sceneAlpha = 0.0;
	// Lamps and fires light the drops along each shell's stretch of ray. The stretches meet at Edges[1], so the first
	// shell to get that far lights both in one pass over the lights
	Raindrop::RayLights rayLights = (Raindrop::RayLights)0;
	float3 nearPointLight = 0.0, farPointLight = 0.0;
	bool lit = false;
	[loop] for (int shellIndex = RainLayers::ShellCount - 1; shellIndex >= 0; --shellIndex)
	{
		const uint shell = uint(shellIndex);
		const float radius = RainLayers::ShellRadius(shell);
		const float thickness = RainLayers::Edges[shell + 1] - RainLayers::Edges[shell];  // m
		// Each shell's cone reaches down only to its ring, as the vertex shader builds it; steeper rays miss it. The
		// drawn cone is the nearest shell's, which reaches furthest down
		if (direction.z * RainLayers::DrawnEdge(shell) < -RainLayers::HalfHeight * radius * GAME_UNIT_TO_M * horizontal)
			continue;
		const float distance = radius / max(horizontal, RainLayers::MinHorizontal);
		const float3 hit = ShellHit(shell, direction, horizontal);
		const float metresToHit = 1.0 / (radius * GAME_UNIT_TO_M);  // Scales hit to the point along the ray at a horizontal distance in m

		// Share of the shell's thickness in front of the scene
		const float inFront = saturate((sceneDistance - RainLayers::Edges[shell]) / thickness);
		// The nearest shell's veil counts drops from the camera out, not from its inner edge, or it would start along a
		// visible line on flat ground. Tested before the occlusion map, so a shell behind the scene skips its load
		const float veilLength = shell == 0 ? min(sceneDistance, RainLayers::Edges[1]) : thickness * inFront;  // m
		if (veilLength <= 0.0)
			continue;

		// The stretch of ray the shell's rain fills in front of the scene, m of horizontal distance. The nearest shell's
		// counts from the camera out
		const float veilNear = shell == 0 ? 0.0 : RainLayers::Edges[shell];
		const float veilFar = min(sceneDistance, RainLayers::Edges[shell + 1]);

		// Cover is tested along the stretch, not at the shell, which can lie out in the open past an arch or eave while the
		// rain drawn in front of it is under that cover (see OpenShare). Without Skylighting, the nearest shell carries cover
		// out past the precipitation occlusion map's edge, where nearly all of its stretch lies: looking up into an arch, the
		// stretch leaves the map still under the vault. The far shell takes points past the edge as open sky, so standing
		// under a roof or bridge that reaches the edge doesn't hide the rain out in the open beyond it. With Skylighting its
		// wider capture tests both shells' points and neither carries cover. The haze keeps the open share of the whole
		// stretch. The nearest shell's streaks stand only for drops past its inner edge, so they keep the open share of that
		// part: looking into an arch from the rain, the stretch from the camera to the arch is open but the drops past the
		// inner edge can all be under it
		const bool carryCover = shell == 0;
		const float hazeOpen = OpenShare(occlusionTransform, direction, horizontal, veilNear, veilFar, coverJitter, underwater, carryCover);
		float streakOpen = hazeOpen;
		[branch] if (shell == 0)
			streakOpen = sceneDistance > RainLayers::Edges[0] ? OpenShare(occlusionTransform, direction, horizontal, RainLayers::Edges[0], veilFar, coverJitter, underwater, true) : 0.0;
		if (max(hazeOpen, streakOpen) <= 0.0)
			continue;
		const float openVeil = veilLength * hazeOpen;  // m of the stretch out in the rain

		// The nearest shell's streaks fade in where the engine's drops thin out, so there's no seam
		const float streakFade = shell == 0 ? smoothstep(0.0, 1.0, saturate((sceneDistance - RainLayers::Edges[0]) / RainLayers::StreakFadeIn)) : 1.0;
		const float streakFront = inFront * streakFade * streakOpen;

		const float columnWidth = Math::TAU * radius / columnCount;
		const float columnsPerUnit = 1.0 / columnWidth;
		const float columnWidthM = columnWidth * GAME_UNIT_TO_M;
		const float plainPixelHeight = distance * pixelAngle / horizontal;  // A pixel's height on the unmoved shell

		// The far shell's gust comes from the fields: over its whole stretch, or where the scene cuts the stretch short,
		// between the shortened stretches they hold. The nearest shell's, and the far one's where the fields skipped the
		// shortened stretches, is read here
		float gust = RainLayers::NoGust;
		[branch] if (shell == RainLayers::ShellCount - 1)
			gust = veilFar >= RainLayers::Edges[shell + 1] ? nearFields.a : FieldsStretchGust(fieldsUV, fieldsSize.xy, veilFar);
		[branch] if (gust < 0.0)
			gust = StretchGust(direction, horizontal, veilNear, veilFar);
		// Lamps and fires light the drops in the same stretch of ray. Drawn drops each take the light at their own depth
		// from the lights that reach the stretch most, and the mean of the others; the rest take the mean from all of them
		const float unitsPerMetre = distance * metresToHit;  // Ray length per m of horizontal distance, the same for every shell
		const float rayNear = veilNear * unitsPerMetre, rayFar = veilFar * unitsPerMetre;
		[branch] if (!lit)
		{
			nearPointLight = Raindrop::PointLightAlongRays(direction, 0.0, min(sceneDistance, RainLayers::Edges[1]) * unitsPerMetre,
				min(sceneDistance, RainLayers::Edges[2]) * unitsPerMetre, rayLights, farPointLight);
			lit = true;
		}
		const float3 meanLight = backgroundLight + (shell == 0 ? nearPointLight : farPointLight);
		const float3 drawnDropBase = backgroundLight + rayLights.rest;  // A drawn drop's light before its picked lights
		// The far shell mostly carries motion and haze: it tests one streak fewer per size, and lights each streak with the
		// stretch's mean light rather than the picked lights at its own depth
		const float maxOverlap = max(1.0, SharedData::realRainSettings.ShellOverlap - float(shell));
		const float maxCells = 2.0 * maxOverlap + 2.0;  // Max cells a pixel walks per class
		const bool lightEachDrop = shell == 0 && rayLights.count > 0;

		// Every drop as an even haze, which replaces the streaks looking up
		const float hazeCoverage = shellDensity * crossSection * openVeil * gust;
		float alpha = 1.0 - exp(-hazeCoverage);
		float3 light = meanLight;

		float transmittance = 1.0;
		float meanCoverage = 0.0;
		float3 streakLight = 0.0;  // Sum of each drawn streak's coverage times its drop's light
		float streakWeight = 0.0;  // Sum of the drawn streaks' coverage
		[branch] if (upFade > 0.0)
		{
			[unroll] for (uint c = 0; c < RainLayers::ClassCount; ++c)
			{
				const float minimum = RainLayers::ClassEdges[c];
				// x: fall speed relative to the engine's drops; y: m^2 per m^3; z: drops per m^3; w: Raindrop::SampleDiameter span
				const float4 sizeClass = SharedData::realRainSettings.ShellClasses[c];
				const float speedScale = sizeClass.x;
				const float fall = dropVelocity.z * speedScale;
				const float streakHeight = abs(fall) * exposure;
				// Cell height that gives one drop per cell at the class's real density over this shell's thickness
				const float trueCell = 1.0 / (shellDensity * sizeClass.z * thickness * columnWidthM);  // m
				// Cells are kept tall enough that a pixel tests about maxOverlap streaks; skipped drops go into meanCoverage. The
				// budget uses the unmoved shell's pixel height, so the rounding steps stay fixed in view instead of sliding with
				// the camera's motion
				const float budgetCell = max(streakHeight, plainPixelHeight) * GAME_UNIT_TO_M / maxOverlap;
				const float cellsPerCube = max(1.0, round(cubeSize * GAME_UNIT_TO_M / max(trueCell, budgetCell)));
				const float cell = cubeSize / cellsPerCube;
				const bool hazeOnly = shell == RainLayers::ShellCount - 1 && c < RainLayers::FarHazeClasses;
				const float drawnShare = hazeOnly ? 0.0 : saturate(trueCell / (cell * GAME_UNIT_TO_M));
				meanCoverage += (1.0 - drawnShare) * shellDensity * sizeClass.y * openVeil * gust;
				// Where the streaks are faded out (the nearest shell, with the scene inside its inner edge) every streak's
				// coverage is 0, so only the skipped drops' even cover above counts; so it is for a class drawn only as haze
				[branch] if (streakFront <= 0.0 || hazeOnly) continue;

				// A point's column is where its drop's path crossed the anchor height, so each drop keeps its column while it
				// falls, whatever the camera does. The path is taken from the motion history at the drop's fall time from the
				// anchor and straightened around the plain shell hit, so the ray meets the shell where its drops pass a radius
				// from that path
				const float fallSpeed = max(abs(fall), 1e-3);  // Game units per real s
				const float fallTime = RainLayers::AnchorTime - hit.z / fallSpeed;
				// The rate is averaged over a window around the fall time, so frame-to-frame noise in the history does not
				// band the shell by height
				const float4 path = DriftAt(fallTime, drift);
				const float2 lean = path.zw / -fallSpeed;  // Sideways travel per unit of fall, at the hit's height
				float2 anchor = path.xy - lean * hit.z;    // The straightened path's offset at camera height
				anchor *= min(1.0, RainLayers::MaxAnchorShift * radius / max(length(anchor), 1e-6));
				const float2 slant = direction.xy - lean * direction.z;
				const float across = max(length(slant), 1e-3);
				const float slantAnchor = dot(slant, anchor);
				const float classDistance = (slantAnchor + sqrt(max(slantAnchor * slantAnchor - across * across * (dot(anchor, anchor) - radius * radius), 0.0))) / (across * across);
				const float3 classHit = direction * classDistance;
				const float2 base = slant * classDistance - anchor;
				const float baseAngle = atan2(base.y, base.x);
				const float tangential = dot(drift, float2(-base.y, base.x)) * rsqrt(max(dot(base, base), 1e-12));  // Along the shell
				const float streakLength = length(float2(tangential, fall)) * exposure;
				const float classPixel = classDistance * pixelAngle;  // Pixel footprint at the hit, game units
				const float classPixelHeight = classPixel / across;   // That pixel's height on the shell
				const uint layer = shell * RainLayers::ClassCount + c;
				const float u = (baseAngle / Math::TAU + RainLayers::LayerTurns[layer]) * columnCount;  // In columns
				// Height in a frame falling with this class. fallPhase wraps over whole rain volumes, which the cells divide evenly
				const float v = classHit.z + FrameBuffer::CameraPosAdjust.z - speedScale * fallPhase;

				const float pixelColumns = classPixel * columnsPerUnit;  // Pixel width, in columns
				// The walk below divides by the pixel's size; its reciprocals are the same for every cell
				const float inversePixelColumns = 1.0 / pixelColumns;
				const float inversePixelHeight = 1.0 / classPixelHeight;
				// Every streak overlapping the pixel's height, so streaks shorter than a pixel are filtered, not point-sampled
				const float lastCell = floor((v + 0.5 * classPixelHeight) / cell);
				const float firstCell = max(floor((v - 0.5 * classPixelHeight - streakHeight) / cell), lastCell - (maxCells - 1.0));
				// Cells repeat every cube. The walk steps down one cell at a time, so the wrapped index steps down with it,
				// starting one above lastCell's. The float wrap can land on cellsPerCube itself when lastCell is a whole
				// number of cubes, which is cell 0
				const uint wholeCellsPerCube = uint(cellsPerCube);
				const uint lastCellIndex = uint(lastCell - cellsPerCube * floor(lastCell / cellsPerCube));
				uint cellIndex = (lastCellIndex >= wholeCellsPerCube ? 0u : lastCellIndex) + 1u;
				for (float j = lastCell; j >= firstCell; j -= 1.0) {
					cellIndex = (cellIndex == 0u ? wholeCellsPerCube : cellIndex) - 1u;
					// Each row shifts its columns by a random fraction, like bricks, so column edges don't line up into stripes
					const float stagger = RowStagger(cellIndex, layer);
					const float column = floor(u + stagger);
					const uint columnIndex = uint(int(column)) & columnMask;
					const uint3 hash = Random::pcg3d(uint3(columnIndex, cellIndex, layer));
					const float3 r = (hash >> 8) / 16777216.0;
					// The streak trails above the drop; share of the pixel's height it covers
					const float bottom = (j + r.x) * cell;
					const float overlapV = max(0.0, min(v + 0.5 * classPixelHeight, bottom + streakHeight) - max(v - 0.5 * classPixelHeight, bottom)) * inversePixelHeight;
					if (overlapV <= 0.0)
						continue;
					const float dropRadius = 0.5e-3 * Raindrop::SampleDiameter(r.z, minimum, inverseDiameterRate, sizeClass.w) / GAME_UNIT_TO_M;
					// Widths in columns. The streak stays inside its column, so it's never cut off at an edge
					const float width = max(2.0 * dropRadius * columnsPerUnit, pixelColumns);
					const float center = column - stagger + 0.5 * min(width, 1.0) + r.y * max(1.0 - width, 0.0);
					const float overlap = max(0.0, min(u + 0.5 * pixelColumns, center + 0.5 * width) - max(u - 0.5 * pixelColumns, center - 0.5 * width)) * inversePixelColumns;
					// Coverage as the eye resolves it, spread over the pixel
					const float eyeWidth = max(2.0 * dropRadius, classDistance * Raindrop::EyeAcuity);
					const float coverage = saturate(shellVisibility * Raindrop::StreakCoverage(dropRadius, streakLength, eyeWidth) * overlap * overlapV * streakFront * gust);
					transmittance *= 1.0 - coverage;
					float3 dropLight = meanLight;
					// The drop's depth in the shell's stretch of ray, spread evenly like the shell's drops
					[branch] if (lightEachDrop)
					{
						// The hash's low bytes, unused by r, give a fourth independent draw
						const float depth = ((hash.x & 0xFFu) | (hash.y & 0xFFu) << 8 | (hash.z & 0xFFu) << 16) / 16777216.0;
						dropLight = drawnDropBase + Raindrop::PointLightAt(rayLights, direction, lerp(rayNear, rayFar, depth));
					}
					streakLight += coverage * dropLight;
					streakWeight += coverage;
				}
			}
			// The drawn streaks and the skipped drops' even cover, each with its own light
			const float skipped = 1.0 - exp(-meanCoverage);
			const float3 streakMix = (streakLight + skipped * meanLight) / max(streakWeight + skipped, 1e-6);
			const float streakAlpha = saturate(1.0 - transmittance * exp(-meanCoverage));
			const float blended = lerp(alpha, streakAlpha, upFade);
			light = (alpha * (1.0 - upFade) * meanLight + streakAlpha * upFade * streakMix) / max(blended, 1e-6);
			alpha = blended;
		}
		float3 color = ColorManagement::LinearToScene(light);

#		if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
		if (SharedData::PostWaterComposite) {
			const float3 transmittance = shell == 0 ? nearFields.rgb : TexShellFields.SampleLevel(SampShellFields, float3(fieldsUV, 2.0 * shell), 0).rgb;
			const float3 luminance = TexShellFields.SampleLevel(SampShellFields, float3(fieldsUV, 2.0 * shell + 1.0), 0).rgb;
			color = ColorManagement::SceneColor::ScaleAndAddLinear(color, transmittance, luminance);
		}
#		endif
		sceneColor = color * alpha + sceneColor * (1.0 - alpha);
		sceneAlpha = alpha + sceneAlpha * (1.0 - alpha);
	}
	if (sceneAlpha <= 0.0)
		discard;

	PS_OUTPUT psout;
	psout.Color = float4(PreExposure::Encode(sceneColor / sceneAlpha), sceneAlpha);
	psout.Normal = float4(0, 1, 0, sceneAlpha);
	return psout;
}
#	endif
#endif
