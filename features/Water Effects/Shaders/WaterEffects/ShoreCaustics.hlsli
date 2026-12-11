// Reflected shoreline caustics. Included only by DeferredCompositeCS.hlsl (b1).
Texture2D<float4> WaterCaustics : register(t65);

Texture2D<float4> ShoreFlowMap : register(t66);
SamplerState ShoreFlowMapSampler : register(s4);

// Generator stores cell rows bottom-up, so V subtracts the fractional row.
bool GetFlowmapUV(float2 absoluteWorldXY, out float2 uv)
{
	float2 cellUV = absoluteWorldXY / 4096.0;
	float2 cell = floor(cellUV);
	float2 fracUV = cellUV - cell;

	uv = float2(
		(cell.x + ShoreCausticsFlowMap.z + fracUV.x) / ShoreCausticsFlowMap.x,
		(ShoreCausticsFlowMap.y - (cell.y + ShoreCausticsFlowMap.w) - fracUV.y) / ShoreCausticsFlowMap.y);

	// Outside the mosaic would wrap onto another area: treat as land.
	return !(any(uv < 0.0) || any(uv >= 1.0));
}

// xy = flow in [-1, 1], z = water mask / current strength.
float3 SampleFlowmap(float2 absoluteWorldXY)
{
	float2 uv = 0.0;
	if (!GetFlowmapUV(absoluteWorldXY, uv))
		return float3(0.0, 0.0, 0.0);

	// Mip 2 for a smooth direction. Blue is zero on land.
	float4 flow = ShoreFlowMap.SampleLevel(ShoreFlowMapSampler, uv, 2.0);
	return float3(flow.xy * 2.0 - 1.0, saturate(flow.z));
}

// Presence at mip 0: mip 2 bleeds water onto the shore.
bool FlowmapHasWaterAtSubCell(float2 absoluteWorldXY)
{
	float2 uv = 0.0;
	if (!GetFlowmapUV(absoluteWorldXY, uv))
		return false;

	float2 texelCount = float2(ShoreCausticsFlowMap.x, ShoreCausticsFlowMap.y) * 4096.0 / 64.0;
	float2 subCellUV = (floor(uv * texelCount) + 0.5) / texelCount;

	float atPoint = ShoreFlowMap.SampleLevel(ShoreFlowMapSampler, uv, 0.0).z;
	float atCentre = ShoreFlowMap.SampleLevel(ShoreFlowMapSampler, subCellUV, 0.0).z;

	return atPoint > 0.0 && atCentre > 0.0;
}

// One 64-unit texel per world slot, absolute Z. Slot = cell coord mod 32.
// No filtering: a filtered edge would leak water onto the shore.
Texture2D<float> ShoreWaterHeightfield : register(t75);

static const float SHORE_NO_WATER_HEIGHT = -1.0e38;  // at or below: no water

bool TryGetWaterSurfaceZ(float2 absoluteWorldXY, out float waterZAbsolute)
{
	waterZAbsolute = 0.0;

	float2 cellUV = absoluteWorldXY / 4096.0;
	float2 cell = floor(cellUV);
	float2 fracUV = cellUV - cell;

	// Must match MaskSlotOf on the CPU, negative cells included.
	int2 slot = int2(cell) & 31;
	int2 texel = slot * 64 + min(int2(fracUV * 64.0), 63);
	float surfaceZ = ShoreWaterHeightfield.Load(int3(texel, 0));
	if (surfaceZ <= SHORE_NO_WATER_HEIGHT)
		return false;

	waterZAbsolute = surfaceZ;
	return true;
}

// Per-cell record: .x = water height, .y = tile built.
Texture2D<float2> ShoreWaterHeight : register(t76);

static const float SHORE_HEIGHT_UNQUERIED = -3.35e38;  // at or below: slot not queried

bool GetCellWaterData(float2 absoluteWorldXY, out float waterZAbsolute, out bool tileValid)
{
	waterZAbsolute = 0.0;
	tileValid = false;

	if (ShoreCausticsFrame.y < 0.5)
		return false;

	float2 cellUV = absoluteWorldXY / 4096.0;
	float2 cell = floor(cellUV);
	int2 slot = int2(cell) & 31;
	float2 heightValidity = ShoreWaterHeight.Load(int3(slot, 0));
	if (heightValidity.x <= SHORE_HEIGHT_UNQUERIED)
		return false;

	waterZAbsolute = heightValidity.x;
	tileValid = heightValidity.y > 0.5;
	return true;
}

// A built tile is authoritative. Otherwise record height + flowmap presence.
bool TryGetWaterAt(float2 absoluteWorldXY, out float waterZAbsolute)
{
	waterZAbsolute = 0.0;

	float cellZAbsolute;
	bool tileValid;
	if (!GetCellWaterData(absoluteWorldXY, cellZAbsolute, tileValid))
		return false;

	if (tileValid)
		return TryGetWaterSurfaceZ(absoluteWorldXY, waterZAbsolute);

	// No tile: heightfield is untrusted, and placed volumes stay invisible.
	if (cellZAbsolute <= SHORE_NO_WATER_HEIGHT)
		return false;
	if (ShoreCausticsFlowMap.x > 0.0 && ShoreCausticsFlowMap.y > 0.0) {
		if (!FlowmapHasWaterAtSubCell(absoluteWorldXY))
			return false;
		waterZAbsolute = cellZAbsolute;
		return true;
	}
	return false;
}

bool HasExposedWater(float2 absoluteWorldXY)
{
	if (ShoreCausticsFrame.y <= 0.5)
		return FlowmapHasWaterAtSubCell(absoluteWorldXY);
	float waterZAbsolute = 0.0;
	return TryGetWaterSurfaceZ(absoluteWorldXY, waterZAbsolute);
}

namespace WaterEffects
{
	static const float NO_WATER_SENTINEL = -2147483648.0;  // INT_MIN, matches SharedData::GetWaterData .w

	static const float SHORE_STRENGTH = 0.5;
	static const float SHORE_REACH_METRES = 20;  // maximum reflected ray length
	static const float SHORE_DISTANCE_BLUR = 10.0;
	static const float SHORE_EDGE_SOFTNESS = 1.5;
	static const float SHORE_REFRACTION = 4.0;
	static const float SHORE_DISPERSION = 0.15;
	static const float SHORE_WOBBLE = 2.5;
	static const float SHORE_MOON_STRENGTH = 0.5;
	static const float SHORE_NOON_FADE = 0.5;
	static const float2 SHORE_FALLBACK_FLOW_DIR = float2(1.0, 0.0);  // fallback current along +X

	static const float BLUR_METRES_PER_MIP = 20.0;
	static const float DISPERSION_METRES = 16.0;
	static const float MAX_BLUR_MIP = 3.0;
	static const float MIN_RECEIVER_HEIGHT = 12.0;  // ~17 cm, stops the surface lighting itself

	// direction points FROM the light TO the surface.
	struct CausticsLight
	{
		float3 direction;
		float3 color;
		float weight;
	};

	struct WaterSource
	{
		float3 waterPos;
		float waterZ;
		float2 flowDir;
		float flowSpeed;
		float flowStrength;
		bool flowIsExact;
	};

	// Absolute point required: a camera-relative one drifts with the camera.
	float2 LocalFlowDirection(float2 absoluteWaterXY, float2 baseDir, float time)
	{
		float angle = sin(dot(absoluteWaterXY, float2(0.0011, 0.0007)) + time * 0.035) * 0.1 + sin(dot(absoluteWaterXY, float2(-0.0006, 0.0014)) - time * 0.023) * 0.07;
		float s, c;
		sincos(angle, s, c);
		return float2(baseDir.x * c - baseDir.y * s, baseDir.x * s + baseDir.y * c);
	}

	float CausticsHash(float2 p)
	{
		p = frac(p * float2(123.34, 456.21));
		p += dot(p, p + 45.32);
		return frac(p.x * p.y);
	}

	float CausticsValueNoise(float2 p)
	{
		float2 i = floor(p);
		float2 f = frac(p);
		float2 u = f * f * (3.0 - 2.0 * f);
		float a = CausticsHash(i);
		float b = CausticsHash(i + float2(1.0, 0.0));
		float c = CausticsHash(i + float2(0.0, 1.0));
		float d = CausticsHash(i + float2(1.0, 1.0));
		return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
	}

	float CausticsNoise(float2 patternUV, float time, float flowSpeed)
	{
		float2 drift = float2(time * 0.31, -time * 0.19) * max(flowSpeed, 0.25);
		float2 p = patternUV * 12.0 + drift;
		return CausticsValueNoise(p) * 0.6 + CausticsValueNoise(p * 2.17 + 5.1) * 0.4;
	}

	float3 GetWaterNormal(float2 waterPos, float2 flowDir, float flowSpeed, float time, float wobble)
	{
		float2 flowPerp = float2(-flowDir.y, flowDir.x);
		float phaseA = dot(waterPos, flowDir) * 6.2831853 + time * 2.0;
		float phaseB = dot(waterPos, flowPerp) * 4.7123890 + time * 2.6;

		float2 slope = flowDir * (sin(phaseA) * 0.12) + flowPerp * (cos(phaseB) * 0.12);
		slope *= max(flowSpeed, 0.25) * max(wobble, 0.0);

		return float3(slope, 1.0) * rsqrt(dot(slope, slope) + 1.0);
	}

	// Traces to the water point and requires it to be water. World-addressed only.
	bool ResolveWaterSource(
		float3 worldPosition,
		float3 reflectedDir,
		float estimatedWaterZ,
		float2 fallbackFlowDir,
		float fallbackFlowSpeed,
		out WaterSource src)
	{
		src.waterPos = worldPosition;
		src.waterZ = estimatedWaterZ;
		src.flowDir = fallbackFlowDir;
		src.flowSpeed = fallbackFlowSpeed;
		src.flowStrength = 1.0;
		src.flowIsExact = false;

		if (reflectedDir.z <= 0.05)
			return false;

		float heightAbove = worldPosition.z - estimatedWaterZ;
		if (heightAbove < 0.0)
			return false;

		// First guess only: a dry cell height can be far off.
		float3 waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);
		float waterZ = NO_WATER_SENTINEL;
		float3 flow = 0.0.xxx;

		const bool worldLocked = ShoreCausticsFrame.y > 0.5;
		const bool hasFlowmap = ShoreCausticsFlowMap.x > 0.0 && ShoreCausticsFlowMap.y > 0.0;

		if (worldLocked) {
			float2 absXY = waterPos.xy + FrameBuffer::CameraPosAdjust.xy;
			float surfaceZAbsolute;
			if (!TryGetWaterAt(absXY, surfaceZAbsolute))
				return false;  // no water at this spot, or no data yet
			waterZ = surfaceZAbsolute - FrameBuffer::CameraPosAdjust.z;

			// Re-trace on the real height. Skipping this drew on dry geometry.
			heightAbove = worldPosition.z - waterZ;
			if (heightAbove < 0.0)
				return false;
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);

			float correctedZAbsolute;
			if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, correctedZAbsolute))
				return false;
			if (abs(correctedZAbsolute - surfaceZAbsolute) > 1.0) {
				waterZ = correctedZAbsolute - FrameBuffer::CameraPosAdjust.z;
				heightAbove = worldPosition.z - waterZ;
				if (heightAbove < 0.0)
					return false;
				waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);

				float finalZAbsolute;
				if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, finalZAbsolute))
					return false;
				if (abs(finalZAbsolute - correctedZAbsolute) > 1.0)
					return false;
				waterZ = finalZAbsolute - FrameBuffer::CameraPosAdjust.z;
			}

			if (hasFlowmap)
				flow = SampleFlowmap(waterPos.xy + FrameBuffer::CameraPosAdjust.xy);
		} else if (hasFlowmap) {
			// Pre-heightfield fallback: flowmap proves presence, grid gives height.
			if (!HasExposedWater(waterPos.xy + FrameBuffer::CameraPosAdjust.xy))
				return false;
			flow = SampleFlowmap(waterPos.xy + FrameBuffer::CameraPosAdjust.xy);

			float4 cellData = SharedData::GetWaterData(waterPos);
			if (cellData.w <= NO_WATER_SENTINEL / 2.0)
				return false;
			waterZ = cellData.w;

			heightAbove = worldPosition.z - waterZ;
			if (heightAbove < 0.0)
				return false;
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);
			if (!HasExposedWater(waterPos.xy + FrameBuffer::CameraPosAdjust.xy))
				return false;
			flow = SampleFlowmap(waterPos.xy + FrameBuffer::CameraPosAdjust.xy);

			float4 correctedData = SharedData::GetWaterData(waterPos);
			if (correctedData.w <= NO_WATER_SENTINEL / 2.0)
				return false;
			if (abs(correctedData.w - waterZ) > 1.0) {
				float correctedAbove = worldPosition.z - correctedData.w;
				if (correctedAbove < 0.0)
					return false;
				float3 correctedPos = worldPosition - reflectedDir * (correctedAbove / reflectedDir.z);
				if (!HasExposedWater(correctedPos.xy + FrameBuffer::CameraPosAdjust.xy))
					return false;
				flow = SampleFlowmap(correctedPos.xy + FrameBuffer::CameraPosAdjust.xy);
				waterPos = correctedPos;
				waterZ = correctedData.w;
			}
		}

		if (hasFlowmap) {
			src.flowStrength = flow.z;
			src.flowSpeed = fallbackFlowSpeed * (0.2 + 0.8 * flow.z);
			float mapLen = length(flow.xy);
			if (mapLen > 0.05) {
				src.flowDir = flow.xy / mapLen;
				src.flowIsExact = true;
			}
		}

		if (waterZ <= NO_WATER_SENTINEL / 2.0) {
			float4 cellData = SharedData::GetWaterData(waterPos);
			waterZ = cellData.w;
			if (waterZ <= NO_WATER_SENTINEL / 2.0)
				return false;

			heightAbove = worldPosition.z - waterZ;
			if (heightAbove < 0.0)
				return false;
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);

			if (!HasExposedWater(waterPos.xy + FrameBuffer::CameraPosAdjust.xy))
				return false;
		}

		src.waterPos = waterPos;
		src.waterZ = waterZ;
		return true;
	}

	// panOffset is frame-wide and already scaled by time.
	float3 ComputeCausticsFromLight(
		float3 worldPosition,
		float3 worldNormal,
		float2 waterPoint,
		float heightAbove,
		float reachUnits,
		float blurMultiplier,
		float dispersionMultiplier,
		CausticsLight light,
		float2 flowDir,
		float flowSpeed,
		float flowStrength,
		bool flowIsExact,
		float2 panOffset,
		float time)
	{
		float2 absoluteWaterXY = waterPoint + FrameBuffer::CameraPosAdjust.xy;
		float2 waterUV = absoluteWaterXY * 0.005;
		float2 localFlow = flowIsExact ? flowDir : LocalFlowDirection(absoluteWaterXY, flowDir, time);
		float3 waterNormal = GetWaterNormal(waterUV, localFlow, flowSpeed, time, SHORE_WOBBLE);
		float3 R = reflect(light.direction, waterNormal);
		if (R.z <= 0.05)
			return 0.0.xxx;

		// Do not flip by a camera test: up normals turn down.
		float facing = dot(worldNormal, -R);
		float cone = saturate((-worldNormal.z - R.z) * 32.0 + 1.0);
		float acceptance = saturate(facing * 2.0) * cone;
		if (acceptance <= 0.0)
			return 0.0.xxx;

		// Bound ray length, not height alone.
		float rayLength = heightAbove / R.z;
		if (rayLength >= reachUnits)
			return 0.0.xxx;
		float reachT = saturate(rayLength / max(reachUnits, 1e-3));

		float oneMinus = 1.0 - reachT;
		float fade = oneMinus * oneMinus;
		fade *= smoothstep(0.0, 1.0, saturate(oneMinus / SHORE_EDGE_SOFTNESS));

		float2 uv = waterUV;
		float2 wobble = float2(
			sin(uv.y * 3.1 + time * 1.7) + 0.5 * sin(uv.y * 6.7 - time * 2.9),
			cos(uv.x * 2.7 - time * 1.3) + 0.5 * cos(uv.x * 5.9 + time * 3.1));
		uv += wobble * (0.03 * max(SHORE_WOBBLE, 0.0));

		// Shared panOffset: a per-pixel Timer offset shears the pattern.
		float2 uvHigh = uv - panOffset;
		float distanceMetres = rayLength * (1.0 / METRES_TO_UNITS);
		float mip = min(distanceMetres * max(SHORE_DISTANCE_BLUR, 0.0) * blurMultiplier / BLUR_METRES_PER_MIP, MAX_BLUR_MIP);

		float2 refractOffset = waterNormal.xy * (SHORE_REFRACTION * (0.5 + 0.5 * flowStrength) * 0.05);
		float dispersionScale = SHORE_DISPERSION * dispersionMultiplier * (0.2 + distanceMetres / DISPERSION_METRES);
		float2 disp = refractOffset * dispersionScale;

		// A zero dispersion offset makes all three taps identical, so sample once.
		bool chromatic = dot(disp, disp) > 1e-10;

		float highSample = WaterCaustics.SampleLevel(SampColorSampler, uvHigh, mip).x;
		float3 highCol = float3(highSample, highSample, highSample);
		[branch] if (chromatic)
		{
			highCol = float3(
				WaterCaustics.SampleLevel(SampColorSampler, uvHigh - disp, mip).x,
				highSample,
				WaterCaustics.SampleLevel(SampColorSampler, uvHigh + disp, mip).x);
		}

		float3 caustics = highCol;
		caustics = max(0.0.xxx, caustics * 4.0 - 1.0.xxx);  // neutral level is 0.25
		caustics *= 0.35 + 1.3 * CausticsNoise(waterUV, time, flowSpeed);

		return caustics * light.color * light.weight * fade * acceptance;
	}

	bool MakeCausticsLight(float3 toLight, float3 color, float noonFade, out CausticsLight light, out float score)
	{
		light.direction = 0.0.xxx;
		light.color = 0.0.xxx;
		light.weight = 0.0;
		score = 0.0;

		float len2 = dot(toLight, toLight);
		if (len2 < 1e-8)
			return false;

		float luminance = dot(color, float3(0.2126, 0.7152, 0.0722));
		if (luminance <= 1e-4)
			return false;

		float3 dir = -toLight * rsqrt(len2);
		float elevation = -dir.z;
		if (elevation <= 0.01)
			return false;

		light.direction = dir;
		light.color = color;
		light.weight = saturate(1.0 - saturate(noonFade) * elevation * elevation);
		score = luminance * light.weight;
		return true;
	}

	bool LightLandsOnPlane(float2 waterXY, float planeZ)
	{
		float surfaceZAbsolute;
		if (!TryGetWaterAt(waterXY + FrameBuffer::CameraPosAdjust.xy, surfaceZAbsolute))
			return false;
		return abs(surfaceZAbsolute - (planeZ + FrameBuffer::CameraPosAdjust.z)) <= 1.0;
	}

	float3 ComputeCausticsAboveWater(
		float3 worldPosition,
		float3 worldNormal,
		float estimatedWaterZ,
		out float3 outWaterPos)
	{
		outWaterPos = worldPosition;

		const float2 fallbackFlowDir = SHORE_FALLBACK_FLOW_DIR;
		const float fallbackFlowSpeed = 1.0;
		const float reachUnits = SHORE_REACH_METRES * METRES_TO_UNITS;
		const float noonFade = SHORE_NOON_FADE;
		const float moonStrength = SHORE_MOON_STRENGTH;

		// DirLightColor, not SunColor (black most of the day). 0=sun, 1=Masser, 2=Secunda.
		CausticsLight lights[3];
		float scores[3];
		bool has[3];
		has[0] = MakeCausticsLight(SharedData::DirLightDirection.xyz, SharedData::DirLightColor.rgb, noonFade, lights[0], scores[0]);
		has[1] = MakeCausticsLight(SharedData::MasserDirection.xyz, SharedData::MasserColor.rgb * moonStrength, noonFade, lights[1], scores[1]);
		has[2] = MakeCausticsLight(SharedData::SecundaDirection.xyz, SharedData::SecundaColor.rgb * moonStrength, noonFade, lights[2], scores[2]);

		if (has[0]) {
			if (has[1] && abs(dot(lights[0].direction, lights[1].direction)) > 0.995)
				has[1] = false;
			if (has[2] && abs(dot(lights[0].direction, lights[2].direction)) > 0.995)
				has[2] = false;
		}

		// Strict > keeps the sun on a tie.
		int primaryLight = -1;
		float bestScore = 0.0;
		for (int primaryIdx = 0; primaryIdx < 3; ++primaryIdx) {
			if (has[primaryIdx] && (primaryLight < 0 || scores[primaryIdx] > bestScore)) {
				primaryLight = primaryIdx;
				bestScore = scores[primaryIdx];
			}
		}
		if (primaryLight < 0)
			return 0.0.xxx;
		// Tilted normal moves R.z by at most 4.5*s.
		const float tiltMax = 0.12 * 1.4142136 * max(abs(fallbackFlowSpeed), 0.25) * max(SHORE_WOBBLE, 0.0);
		const float reachMargin = 1.0 / 32.0 + 4.5 * tiltMax;
		const float receiverDown = -worldNormal.z;
		bool anyLightReachable = false;
		for (int reachIdx = 0; reachIdx < 3; ++reachIdx)
			anyLightReachable = anyLightReachable || (has[reachIdx] && receiverDown >= -lights[reachIdx].direction.z - reachMargin);
		if (!anyLightReachable)
			return 0.0.xxx;

		float3 primaryReflected = reflect(lights[primaryLight].direction, float3(0.0, 0.0, 1.0));
		WaterSource src;
		if (!ResolveWaterSource(worldPosition, primaryReflected, estimatedWaterZ, fallbackFlowDir, fallbackFlowSpeed, src))
			return 0.0.xxx;

		// Only the water point must be water, not the receiver ground.
		float heightAbove = worldPosition.z - src.waterZ;

		if (heightAbove < MIN_RECEIVER_HEIGHT || heightAbove > reachUnits)
			return 0.0.xxx;

		outWaterPos = src.waterPos;

		float2 panOffset = fallbackFlowDir * (SharedData::Timer * fallbackFlowSpeed * 0.45);
		float3 total = 0.0.xxx;

		for (int lightIdx = 0; lightIdx < 3; ++lightIdx) {
			if (!has[lightIdx] || lights[lightIdx].weight <= 0.0)
				continue;
			float3 R = reflect(lights[lightIdx].direction, float3(0.0, 0.0, 1.0));
			if (R.z <= 0.05)
				continue;
			float2 wpos = worldPosition.xy - R.xy * (heightAbove / R.z);
			if (lightIdx == primaryLight || LightLandsOnPlane(wpos, src.waterZ))
				total += ComputeCausticsFromLight(worldPosition, worldNormal, wpos, heightAbove, reachUnits,
					(lightIdx == 0) ? 1.0 : (lightIdx == 1) ? 1.6 :
															  1.8,
					(lightIdx == 0) ? 1.0 : (lightIdx == 1) ? 0.4 :
															  0.3,
					lights[lightIdx], src.flowDir, src.flowSpeed, src.flowStrength, src.flowIsExact, panOffset, SharedData::Timer);
		}

		return total * SHORE_STRENGTH;
	}

	// World-space only. The composite applies the sun shadow.
	float3 ComputePointLightCaustics(float3 worldPosition, float3 worldNormal)
	{
		const int lightCount = (int)ShorePointCounts.x;
		const int surfaceCount = (int)ShorePointCounts.y;
		if (lightCount <= 0 || surfaceCount <= 0)
			return 0.0.xxx;

		const float3 P = worldPosition + FrameBuffer::CameraPosAdjust.xyz;
		const float2 flowDir = SHORE_FALLBACK_FLOW_DIR;
		const float flowSpeed = 1.0;
		const float2 panOffset = flowDir * (SharedData::Timer * flowSpeed * 0.45);

		float3 total = 0.0.xxx;
		for (int i = 0; i < lightCount; ++i) {
			const float reach = ShorePointLight[i].w;
			if (reach <= 0.0)
				continue;

			const float3 L = ShorePointLight[i].xyz;
			const float3 fromLight = P - L;
			if (dot(fromLight, fromLight) > reach * reach)
				continue;

			for (int j = 0; j < surfaceCount; ++j) {
				const float surfaceZ = ShorePointSurfaceHeights[j];
				if (L.z <= surfaceZ || P.z - surfaceZ < MIN_RECEIVER_HEIGHT)
					continue;

				const float3 mirror = float3(L.x, L.y, 2.0 * surfaceZ - L.z);
				const float t = (surfaceZ - mirror.z) / (P.z - mirror.z);
				const float3 W = mirror + t * (P - mirror);

				const float4 bounds = ShorePointSurface[j];
				if (abs(W.x - bounds.x) > bounds.z || abs(W.y - bounds.y) > bounds.w)
					continue;

				const float3 toWater = W - L;
				const float legLength = length(toWater);
				if (legLength <= 1e-4 || legLength > reach)
					continue;

				const float ratio = legLength / reach;
				CausticsLight light;
				light.direction = toWater / legLength;
				light.color = ShorePointLightColor[i].xyz * saturate(1.0 - ratio * ratio);
				light.weight = 1.0;

				total += ComputeCausticsFromLight(
					worldPosition, worldNormal,
					W.xy - FrameBuffer::CameraPosAdjust.xy,
					P.z - surfaceZ,
					reach * 2.0,
					1.0, 1.0,
					light,
					flowDir, flowSpeed, 1.0, false,
					panOffset, SharedData::Timer);
			}
		}

		return total * SHORE_STRENGTH;
	}
}
