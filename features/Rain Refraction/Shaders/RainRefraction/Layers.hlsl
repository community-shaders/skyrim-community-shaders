// Rain shells: camera-centred cylinders that carry the drops the engine's rain volume is too sparse to hold.
// Drawn right after the rain draw, with its render targets, depth buffer and precipitation occlusion still bound.

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "RainRefraction/Raindrop.hlsli"

namespace RainLayers
{
	static const uint ShellCount = 2;
	static const uint Segments = 64;      // Sides of each cylinder
	static const float HalfHeight = 3.0;  // In shell radii: covers views up to about 70 degrees above and below the horizon
	// Each shell holds the drops between two of these distances in metres and draws them at their geometric mean. The
	// near field, inside the first edge, is left to the engine's drops and their copies, whose rain volume reaches about
	// 9 m from the camera. Beyond the last edge the rain curtains (RainRefraction/Curtains.hlsl) take over.
	static const float Edges[ShellCount + 1] = { 7.0, 16.0, 40.0 };
	// Drops are drawn in size classes, each falling at its own speed, so a class's streaks share one slant
	static const uint ClassCount = 3;
	static const float ClassEdges[ClassCount + 1] = { 0.5, 1.0, 2.0, 5.0 };
	// Drops stand in columns around the camera, one per cell of height. The columns are sized by angle, not by pixels, so
	// the drops lie the same at every resolution and field of view; only when a pixel grows wider than a column, at low
	// resolutions or wide views, do they merge in pairs, so a pixel never spans more than one
	static const float ColumnCount = 4096.0;  // Columns around the cylinder at full detail: about 1.5 pixels each at 1080p
	// Most streaks a pixel tests per class; drops beyond that are folded into the shell's mean coverage instead
	static const float MaxOverlap = 3.0;
	// Looking up, drops fall almost straight at the eye: their streaks shorten to dots that barely cross the view, against a
	// bright, even sky, so the far rain fades from sight and only the near drops coming at the eye still show. The shells
	// fade out over these sines of elevation, before the cylinder's open top, and leave the sky to the particles.
	static const float UpFadeStart = 0.57;  // 35 degrees
	static const float UpFadeEnd = 0.93;    // 68 degrees
	static const uint MaxCells = 8;

	// The nearest shell also carries the veil from the camera out, so it is drawn just in front of the camera, where the
	// depth test keeps it over nearby ground; the others are drawn at their inner edge
	static const float NearVeilStart = 0.5;  // m
	// Streaks of the nearest shell fade in over this distance past its inner edge, where the engine's drops thin out
	static const float StreakFadeIn = 2.0;  // m

	float DrawnEdge(uint shell)
	{
		return shell == 0 ? NearVeilStart : Edges[shell];
	}

	float ShellRadius(uint shell)
	{
		return sqrt(Edges[shell] * Edges[shell + 1]) / GAME_UNIT_TO_M;
	}
}

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
	float3 CameraPosition: TEXCOORD0;  // Camera-relative world position on the cylinder
	nointerpolation float4 Occlusion0: TEXCOORD1;
	nointerpolation float4 Occlusion1: TEXCOORD2;
	nointerpolation float4 Occlusion2: TEXCOORD3;
	nointerpolation float4 Occlusion3: TEXCOORD4;
	nointerpolation uint Shell: TEXCOORD5;
	nointerpolation float CubeSize: TEXCOORD6;
};

#ifdef VSHADER
// The rain draw's own geometry buffer, still bound: its rain-volume transforms map shell points into the precipitation
// occlusion texture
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

VS_OUTPUT main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
	static const uint2 Corners[6] = { uint2(0, 0), uint2(1, 0), uint2(0, 1), uint2(1, 0), uint2(1, 1), uint2(0, 1) };
	// Far shells first, so the alpha blend runs back to front
	const uint shell = RainLayers::ShellCount - 1 - instanceID;
	const uint2 corner = Corners[vertexID % 6];
	const float angle = (vertexID / 6 + corner.x) * Math::TAU / RainLayers::Segments;
	// Drawn at the shell's inner edge, so the depth test keeps it wherever any of its drops lie in front of the scene
	const float radius = RainLayers::DrawnEdge(shell) / GAME_UNIT_TO_M;
	const float3 position = float3(cos(angle) * radius, sin(angle) * radius, (corner.y ? 1.0 : -1.0) * RainLayers::HalfHeight * RainLayers::ShellRadius(shell));

	VS_OUTPUT vsout;
	vsout.Position = mul(FrameBuffer::CameraViewProj, float4(position, 1.0));
	vsout.CameraPosition = position;
	// Camera-relative world -> rain volume model space -> occlusion texture
	const float4x4 occlusion = mul(PrecipitationOcclusionWorldViewProj, mul(InverseAffine(WorldView), FrameBuffer::CameraView));
	vsout.Occlusion0 = occlusion[0];
	vsout.Occlusion1 = occlusion[1];
	vsout.Occlusion2 = occlusion[2];
	vsout.Occlusion3 = occlusion[3];
	vsout.Shell = shell;
	vsout.CubeSize = fVars2.x;
	return vsout;
}
#endif

#ifdef PSHADER
SamplerState SampSourceTexture : register(s0);
SamplerState SampUnderwaterMask : register(s3);
Texture2D<float4> TexPrecipitationOcclusionTexture : register(t2);
Texture2D<float4> TexUnderwaterMask : register(t3);
Texture2D<float> TexSceneDepth : register(t4);  // The depth the rain is tested against, water included; bound by RainRefraction::DrawRainLayers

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

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
	float4 Normal: SV_Target1;
};

PS_OUTPUT main(VS_OUTPUT input)
{
	const uint shell = input.Shell;
	const float radius = RainLayers::ShellRadius(shell);
	const float thickness = RainLayers::Edges[shell + 1] - RainLayers::Edges[shell];  // m
	const float3 direction = normalize(input.CameraPosition);
	const float horizontal = length(direction.xy);
	const float upFade = 1.0 - smoothstep(RainLayers::UpFadeStart, RainLayers::UpFadeEnd, direction.z);
	if (horizontal < 1e-3 || upFade <= 0.0)
		discard;
	const float distance = radius / horizontal;
	const float3 hit = direction * distance;
	const float metresToHit = 1.0 / (radius * GAME_UNIT_TO_M);  // Scales hit to the point along the ray at a horizontal distance in m

	// Rain stops under cover and below water, exactly as for the engine's drops
	float4 occlusionCoord = mul(float4x4(input.Occlusion0, input.Occlusion1, input.Occlusion2, input.Occlusion3), float4(hit, 1.0));
	occlusionCoord.y = -occlusionCoord.y;
	const float2 occlusionUV = (occlusionCoord.xy * 0.5 + 0.5) * TextureSize.x;
	const float occlusion = -occlusionCoord.z + TexPrecipitationOcclusionTexture.Load(int3(occlusionUV, 0)).x;
	const float underwater = TexUnderwaterMask.Sample(SampUnderwaterMask, TextureSize.yz * input.Position.xy).x;
	// The occlusion texture covers only the rain volume around the camera; the far veil's sheets lie beyond it, out in the open
	if (occlusion - underwater < 0.0)
		discard;

	// Share of the shell's thickness in front of the scene: the drawn point lies on the inner edge, so the scene's
	// distance along the ray scales from it by their view depths
	const float sceneDepth = SharedData::GetScreenDepth(TexSceneDepth.Load(int3(input.Position.xy, 0)));
	const float sceneDistance = RainLayers::DrawnEdge(shell) * sceneDepth / input.Position.w;  // m, horizontal
	const float inFront = saturate((sceneDistance - RainLayers::Edges[shell]) / thickness);
	// Real rain hazes everything in front of the scene, so the nearest shell's veil counts the drops from the camera out
	// rather than from its inner edge, where it would switch on along a line on flat ground and water
	const float veilLength = shell == 0 ? min(sceneDistance, RainLayers::Edges[1]) : thickness * inFront;  // m
	// Its streaks fade in where the engine's drops thin out, so neither hands over with a crease
	const float streakFade = shell == 0 ? smoothstep(0.0, 1.0, saturate((sceneDistance - RainLayers::Edges[0]) / RainLayers::StreakFadeIn)) : 1.0;
	const float streakFront = inFront * streakFade;

	// Color of a sub-pixel drop: the light from behind it, plus a faint reflection of the light around it
	float3 color = ColorManagement::LinearToScene(Raindrop::SkyLight(direction) * Raindrop::MeanTransmittance + Raindrop::SkyLight(-direction) * Raindrop::MeanReflectance);
	const float2 screenUV = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition(input.Position.xy * SharedData::BufferDim.zw);

	// Gusts gather the shell's drops into sheets and thin the air between them, veil and streaks alike. The gust is read
	// at two points through the stretch of the ray the shell's rain fills, not on the drawn surface, so a sheet sits at
	// its own distance, ground in front of it hides it, and where the ray's end jumps at a silhouette the gust eases
	const float veilNear = shell == 0 ? 0.0 : RainLayers::Edges[shell];
	const float veilFar = min(sceneDistance, RainLayers::Edges[shell + 1]);
	const float gust = 0.5 * (Raindrop::Gust(hit * (lerp(veilNear, veilFar, 0.25) * metresToHit)) + Raindrop::Gust(hit * (lerp(veilNear, veilFar, 0.75) * metresToHit)));
	if (veilLength <= 0.0)
		discard;

	const float4 dropVelocity = SharedData::rainRefractionSettings.DropVelocity;  // game units per second
	if (dropVelocity.w <= 0.0)
		discard;
	const float fallPhase = SharedData::rainRefractionSettings.FallPhase;
	const float exposure = Raindrop::ShutterTime * SharedData::rainRefractionSettings.MotionStretch;

	const float renderHeight = SharedData::BufferDim.y * FrameBuffer::DynamicResolutionParams1.y;
	const float pixelAngle = 2.0 / (abs(FrameBuffer::CameraProj[1][1]) * renderHeight);
	// The same column count on every shell; a whole number of them closes the cylinder
	const float columnCount = RainLayers::ColumnCount / exp2(max(ceil(log2(pixelAngle * RainLayers::ColumnCount / Math::TAU)), 0.0));
	const float columnWidth = Math::TAU * radius / columnCount;
	const float columnWidthM = columnWidth * GAME_UNIT_TO_M;

	// The shells' drops drift with the wind and the gust at the camera, like the near ones, and the shells are drawn around
	// the camera, so they move relative to it: running at the rain slants it towards the camera, and to the sides it
	// streams past instead of riding along
	const float2 drift = dropVelocity.xy + SharedData::rainRefractionSettings.GustPush.zw - SharedData::rainRefractionSettings.CameraVelocity.xy;

	// Shell Density thins the drops the shells hold; Shell Visibility scales each streak (1 = physical)
	const float shellDensity = SharedData::rainRefractionSettings.ShellDensity;
	const float shellVisibility = SharedData::rainRefractionSettings.ShellVisibility;
	float transmittance = 1.0;
	float meanCoverage = 0.0;
	[unroll] for (uint c = 0; c < RainLayers::ClassCount; ++c)
	{
		const float minimum = RainLayers::ClassEdges[c], maximum = RainLayers::ClassEdges[c + 1];
		const float speedScale = Raindrop::SpeedScale(Raindrop::MeanDiameter(minimum, maximum));
		const float fall = dropVelocity.z * speedScale;
		const float streakHeight = abs(fall) * exposure;
		// The class's drops fall along a slant, drifting this far sideways per unit of height they fall. Its shell leans along
		// the slant, so they fall straight down its side and its columns stay even all round, however hard the wind pushes:
		// the ray is met where it lies the shell's radius from the slanted axis, and each point's column is where its drop's
		// path crosses the camera's height
		const float2 lean = drift / (abs(fall) > 1e-3 ? fall : -1e-3);
		const float across = max(length(direction.xy - lean * direction.z), 1e-3);
		const float classDistance = radius / across;
		const float3 classHit = direction * classDistance;
		const float2 base = classHit.xy - lean * classHit.z;
		const float baseAngle = atan2(base.y, base.x);
		const float tangential = dot(drift, float2(-sin(baseAngle), cos(baseAngle)));
		const float streakLength = length(float2(tangential, fall)) * exposure;
		const float classPixel = classDistance * pixelAngle;       // Pixel footprint at the class's hit, game units
		const float classPixelHeight = classPixel / across;          // The same pixel's span in height on its shell
		// Each shell and class turns its columns by its own angle, so no two layers' columns line up
		const uint layer = shell * RainLayers::ClassCount + c;
		const float turn = (Random::pcg3d(uint3(layer, 0x27D4EB2Fu, 0x165667B1u)).x >> 8) / 16777216.0;
		const float u = (baseAngle / Math::TAU + turn) * columnCount;  // In columns
		// Height in the frame falling with this class; the fall phase wraps over whole rain volumes, which the cells divide
		const float v = classHit.z + FrameBuffer::CameraPosAdjust.z - speedScale * fallPhase;

		// Cell height at which each cell's one drop gives the class's density over this shell's thickness
		const float trueCell = 1.0 / (shellDensity * Raindrop::NumberDensity(minimum, maximum) * thickness * columnWidthM);  // m
		// Cells are kept tall enough that a pixel tests at most about MaxOverlap streaks: sized from the streak as drawn,
		// or from the pixel's height when the streak is shorter, so neither outruns the cells the loop below walks over
		const float budgetCell = max(streakHeight, classPixelHeight) * GAME_UNIT_TO_M / RainLayers::MaxOverlap;
		const float cellsPerCube = max(1.0, round(input.CubeSize * GAME_UNIT_TO_M / max(trueCell, budgetCell)));
		const float cell = input.CubeSize / cellsPerCube;
		const float drawnShare = saturate(trueCell / (cell * GAME_UNIT_TO_M));
		meanCoverage += (1.0 - drawnShare) * shellDensity * Raindrop::CrossSection(minimum, maximum) * veilLength * gust;

		const float pixelColumns = classPixel / columnWidth;  // The pixel's width, in columns
		// Every streak reaching into the pixel's height, so streaks a pixel or shorter are filtered rather than sampled
		const float lastCell = floor((v + 0.5 * classPixelHeight) / cell);
		const float firstCell = max(floor((v - 0.5 * classPixelHeight - streakHeight) / cell), lastCell - (RainLayers::MaxCells - 1));
		for (float j = lastCell; j >= firstCell; j -= 1.0) {
			const uint cellIndex = uint(j - cellsPerCube * floor(j / cellsPerCube));
			// Each row of cells shifts its columns by its own share of a column, as bricks are laid, so no column edge
			// runs on from one row into the next and the streaks never line up into stripes down the view
			const float stagger = (Random::pcg3d(uint3(cellIndex, layer, 0x85EBCA6Bu)).x >> 8) / 16777216.0;
			const float column = floor(u + stagger);
			const uint columnIndex = uint(column - columnCount * floor(column / columnCount));
			const float3 r = (Random::pcg3d(uint3(columnIndex, cellIndex, layer)) >> 8) / 16777216.0;
			// The streak trails above the drop's current height; the share of the pixel's height it fills
			const float bottom = (j + r.x) * cell;
			const float overlapV = max(0.0, min(v + 0.5 * classPixelHeight, bottom + streakHeight) - max(v - 0.5 * classPixelHeight, bottom)) / classPixelHeight;
			if (overlapV <= 0.0)
				continue;
			const float dropRadius = 0.5e-3 * Raindrop::SampleDiameter(r.z, minimum, maximum) / GAME_UNIT_TO_M;
			// Widths in columns. The streak lies wholly inside its column, so none is cut off at a column's edge
			const float width = max(2.0 * dropRadius / columnWidth, pixelColumns);
			const float center = column - stagger + 0.5 * min(width, 1.0) + r.y * max(1.0 - width, 0.0);
			const float overlap = max(0.0, min(u + 0.5 * pixelColumns, center + 0.5 * width) - max(u - 0.5 * pixelColumns, center - 0.5 * width)) / pixelColumns;
			// Coverage as the eye resolves it, drawn over the pixel the streak falls in
			const float eyeWidth = max(2.0 * dropRadius, classDistance * Raindrop::EyeAcuity);
			transmittance *= 1.0 - saturate(shellVisibility * Raindrop::StreakCoverage(dropRadius, streakLength, eyeWidth) * overlap * overlapV * streakFront * gust);
		}
	}
	const float alpha = upFade * saturate(1.0 - transmittance * exp(-meanCoverage));

#	if defined(PHYSICAL_SKY) || defined(EXP_HEIGHT_FOG)
	if (SharedData::PostWaterComposite) {
		const ViewAtmosphere::Medium medium = ViewMedium::SampleViewMedium(hit, screenUV, SampSourceTexture);
		color = ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, medium.luminance);
	}
#	endif

	PS_OUTPUT psout;
	psout.Color = float4(PreExposure::Encode(color), alpha);
	psout.Normal = float4(0, 1, 0, alpha);
	return psout;
}
#endif
