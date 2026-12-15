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
		float blurMultiplier;
		float dispersionMultiplier;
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

	float3 GetWaterNormal(float2 waterPos, float2 flowDir, float flowSpeed, float time)
	{
		float2 flowPerp = float2(-flowDir.y, flowDir.x);
		float phaseA = dot(waterPos, flowDir) * 6.2831853 + time * 2.0;
		float phaseB = dot(waterPos, flowPerp) * 4.7123890 + time * 2.6;

		float2 slope = flowDir * (sin(phaseA) * 0.12) + flowPerp * (cos(phaseB) * 0.12);
		slope *= max(flowSpeed, 0.25) * SHORE_WOBBLE;

		return float3(slope, 1.0) * rsqrt(dot(slope, slope) + 1.0);
	}

	// Traces to the water point and requires it to be water. World-addressed only.
	bool ResolveWaterSource(
		float3 worldPosition,
		float3 reflectedDir,
		float estimatedWaterZ,
		bool estimateIsFallback,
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
			// One lookup at the first projected point, then one re-trace on the loaded height.
			// The loaded height is a real surface height, so on a flat surface the re-traced point lies on the same plane.
			float surfaceZAbsolute;
			if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, surfaceZAbsolute)) {
				if (!estimateIsFallback)
					return false;  // no water at this spot, or no data yet
				// Dry-seed retry: the estimate came from the dry fallback, so re-seed once from the cell at the first projected point.
				float4 cellData = SharedData::GetWaterData(waterPos);
				if (cellData.w <= NO_WATER_SENTINEL / 2.0)
					return false;
				float retryHeight = worldPosition.z - cellData.w;
				if (retryHeight < 0.0)
					return false;
				waterPos = worldPosition - reflectedDir * (retryHeight / reflectedDir.z);
				if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, surfaceZAbsolute))
					return false;
			}
			waterZ = surfaceZAbsolute - FrameBuffer::CameraPosAdjust.z;

			heightAbove = worldPosition.z - waterZ;
			if (heightAbove < 0.0)
				return false;
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);

			if (hasFlowmap)
				flow = SampleFlowmap(waterPos.xy + FrameBuffer::CameraPosAdjust.xy);
		} else if (hasFlowmap) {
			// Pre-heightfield fallback: flowmap proves presence, grid gives height. One presence check, one re-trace.
			if (!HasExposedWater(waterPos.xy + FrameBuffer::CameraPosAdjust.xy))
				return false;

			float4 cellData = SharedData::GetWaterData(waterPos);
			if (cellData.w <= NO_WATER_SENTINEL / 2.0)
				return false;
			waterZ = cellData.w;

			heightAbove = worldPosition.z - waterZ;
			if (heightAbove < 0.0)
				return false;
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);
			flow = SampleFlowmap(waterPos.xy + FrameBuffer::CameraPosAdjust.xy);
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

		if (waterZ <= NO_WATER_SENTINEL / 2.0)
			return false;

		src.waterPos = waterPos;
		src.waterZ = waterZ;
		return true;
	}

	// Tilted water normal at one water point, with no texture loads. Callers run the acceptance test on it
	// before paying for pattern samples.
	float3 ComputeWaterNormalAt(
		float2 waterPoint,
		float2 flowDir,
		float flowSpeed,
		bool flowIsExact,
		out float2 waterUV)
	{
		const float time = SharedData::Timer;
		float2 absoluteWaterXY = waterPoint + FrameBuffer::CameraPosAdjust.xy;
		waterUV = absoluteWaterXY * 0.005;
		float2 localFlow = flowIsExact ? flowDir : LocalFlowDirection(absoluteWaterXY, flowDir, time);
		return GetWaterNormal(waterUV, localFlow, flowSpeed, time);
	}

	// Facing acceptance and reach fade for one reflected ray. Zero when the receiver cannot be lit.
	float CausticsAcceptance(
		float3 R,
		float3 worldNormal,
		float heightAbove,
		float reachUnits,
		out float fade)
	{
		fade = 0.0;
		if (R.z <= 0.05)
			return 0.0;

		// Do not flip by a camera test: up normals turn down. The up-facing entry reject handles top faces; facing alone admits vertical walls.
		float facing = dot(worldNormal, -R);
		float acceptance = saturate(facing * 2.0);
		if (acceptance <= 0.0)
			return 0.0;

		// Bound ray length, not height alone.
		float rayLength = heightAbove / R.z;
		if (rayLength >= reachUnits)
			return 0.0;
		float reachT = saturate(rayLength / max(reachUnits, 1e-3));

		float oneMinus = 1.0 - reachT;
		fade = oneMinus * oneMinus;
		fade *= smoothstep(0.0, 1.0, saturate(oneMinus / SHORE_EDGE_SOFTNESS));
		return acceptance;
	}

	// Pattern at one water point. Light-independent given the point, so callers sample once and reuse it per light.
	// panOffset is frame-wide and already scaled by time. rayLength only sets the distance mip blur.
	float3 SampleCausticsPattern(
		float2 waterUV,
		float3 waterNormal,
		float rayLength,
		float flowSpeed,
		float flowStrength,
		float2 panOffset,
		float blurMultiplier,
		float dispersionMultiplier)
	{
		const float time = SharedData::Timer;

		float2 uv = waterUV;
		float2 wobble = float2(
			sin(uv.y * 3.1 + time * 1.7) + 0.5 * sin(uv.y * 6.7 - time * 2.9),
			cos(uv.x * 2.7 - time * 1.3) + 0.5 * cos(uv.x * 5.9 + time * 3.1));
		uv += wobble * (0.03 * SHORE_WOBBLE);

		// Shared panOffset: a per-pixel Timer offset shears the pattern.
		float2 uvHigh = uv - panOffset;
		float distanceMetres = rayLength * (1.0 / METRES_TO_UNITS);
		float mip = min(distanceMetres * SHORE_DISTANCE_BLUR * blurMultiplier / BLUR_METRES_PER_MIP, MAX_BLUR_MIP);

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
		return caustics;
	}

	// One light's term for a sampled pattern.
	float3 CausticsLightTerm(
		float3 patternColor,
		float3 waterNormal,
		float3 worldNormal,
		float heightAbove,
		float reachUnits,
		CausticsLight light)
	{
		float fade;
		float acceptance = CausticsAcceptance(reflect(light.direction, waterNormal), worldNormal, heightAbove, reachUnits, fade);
		if (acceptance <= 0.0)
			return 0.0.xxx;
		return patternColor * light.color * light.weight * fade * acceptance;
	}

	bool MakeCausticsLight(float3 toLight, float3 color, float noonFade, out CausticsLight light, out float score)
	{
		light.direction = 0.0.xxx;
		light.color = 0.0.xxx;
		light.weight = 0.0;
		light.blurMultiplier = 1.0;
		light.dispersionMultiplier = 1.0;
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

	// Flat-water facing pre-check with a tilt margin. The exact tilted test runs per light below.
	bool LightPassesFacingPrecheck(CausticsLight light, bool hasLight, float3 worldNormal)
	{
		if (!hasLight || light.weight <= 0.0)
			return false;
		float3 flatR = reflect(light.direction, float3(0.0, 0.0, 1.0));
		if (flatR.z <= 0.05)
			return false;
		return dot(worldNormal, -flatR) > -0.35;
	}

	bool LightAccepts(
		CausticsLight light,
		bool hasLight,
		float3 waterNormal,
		float3 worldNormal,
		float heightAbove,
		float reachUnits)
	{
		if (!hasLight || light.weight <= 0.0)
			return false;
		float acceptFade;
		return CausticsAcceptance(reflect(light.direction, waterNormal), worldNormal, heightAbove, reachUnits, acceptFade) > 0.0;
	}

	float3 ComputeCausticsAboveWater(
		float3 worldPosition,
		float3 worldNormal,
		out float3 outSunTerm,
		out float3 outSunWaterPos)
	{
		outSunTerm = 0.0.xxx;
		outSunWaterPos = worldPosition;

		// Reflected light travels upward, so up-facing receivers cannot receive it.
		if (worldNormal.z > 0.1)
			return 0.0.xxx;

		const float2 fallbackFlowDir = SHORE_FALLBACK_FLOW_DIR;
		const float fallbackFlowSpeed = 1.0;
		const float reachUnits = SHORE_REACH_METRES * METRES_TO_UNITS;
		const float noonFade = SHORE_NOON_FADE;
		const float moonStrength = SHORE_MOON_STRENGTH;

		// Scalar lights, in registers. Local arrays indexed dynamically cost more than the rest of the preamble.
		// DirLightColor, not SunColor (black most of the day).
		CausticsLight sunLight;
		CausticsLight masserLight;
		CausticsLight secundaLight;
		float sunScore;
		float masserScore;
		float secundaScore;
		bool hasSun = MakeCausticsLight(SharedData::DirLightDirection.xyz, SharedData::DirLightColor.rgb, noonFade, sunLight, sunScore);
		bool hasMasser = MakeCausticsLight(SharedData::MasserDirection.xyz, SharedData::MasserColor.rgb * moonStrength, noonFade, masserLight, masserScore);
		bool hasSecunda = MakeCausticsLight(SharedData::SecundaDirection.xyz, SharedData::SecundaColor.rgb * moonStrength, noonFade, secundaLight, secundaScore);

		sunLight.blurMultiplier = 1.0;
		sunLight.dispersionMultiplier = 1.0;
		masserLight.blurMultiplier = 1.6;
		masserLight.dispersionMultiplier = 0.4;
		secundaLight.blurMultiplier = 1.8;
		secundaLight.dispersionMultiplier = 0.3;

		if (hasSun) {
			if (hasMasser && abs(dot(sunLight.direction, masserLight.direction)) > 0.995)
				hasMasser = false;
			if (hasSecunda && abs(dot(sunLight.direction, secundaLight.direction)) > 0.995)
				hasSecunda = false;
		}

		// Strict > keeps the sun on a tie.
		CausticsLight primaryLight = sunLight;
		float bestScore = 0.0;
		bool hasPrimary = false;
		if (hasSun && sunLight.direction.z < -0.05 && (!hasPrimary || sunScore > bestScore)) {
			primaryLight = sunLight;
			bestScore = sunScore;
			hasPrimary = true;
		}
		if (hasMasser && masserLight.direction.z < -0.05 && (!hasPrimary || masserScore > bestScore)) {
			primaryLight = masserLight;
			bestScore = masserScore;
			hasPrimary = true;
		}
		if (hasSecunda && secundaLight.direction.z < -0.05 && (!hasPrimary || secundaScore > bestScore)) {
			primaryLight = secundaLight;
			bestScore = secundaScore;
			hasPrimary = true;
		}
		if (!hasPrimary)
			return 0.0.xxx;
		// Tilted normal moves R.z by at most 4.5*s.
		const float tiltMax = 0.12 * 1.4142136 * fallbackFlowSpeed * SHORE_WOBBLE;
		const float reachMargin = 1.0 / 32.0 + 4.5 * tiltMax;
		const float receiverDown = -worldNormal.z;
		bool anyLightReachable = (hasSun && receiverDown >= -sunLight.direction.z - reachMargin) ||
		                         (hasMasser && receiverDown >= -masserLight.direction.z - reachMargin) ||
		                         (hasSecunda && receiverDown >= -secundaLight.direction.z - reachMargin);
		if (!anyLightReachable)
			return 0.0.xxx;

		float3 primaryReflected = reflect(primaryLight.direction, float3(0.0, 0.0, 1.0));

		if (!LightPassesFacingPrecheck(sunLight, hasSun, worldNormal) &&
			!LightPassesFacingPrecheck(masserLight, hasMasser, worldNormal) &&
			!LightPassesFacingPrecheck(secundaLight, hasSecunda, worldNormal))
			return 0.0.xxx;

		// Estimated water height from the receiver cell. Read only for receivers that reach this point.
		const float4 receiverWaterData = SharedData::GetWaterData(worldPosition);
		const bool estimateIsFallback = receiverWaterData.w <= NO_WATER_SENTINEL / 2.0;
		const float estimatedWaterZ = !estimateIsFallback ? receiverWaterData.w : (worldPosition.z - 70.0);

		WaterSource src;
		if (!ResolveWaterSource(worldPosition, primaryReflected, estimatedWaterZ, estimateIsFallback, fallbackFlowDir, fallbackFlowSpeed, src))
			return 0.0.xxx;

		// Only the water point must be water, not the receiver ground.
		float heightAbove = worldPosition.z - src.waterZ;

		if (heightAbove < MIN_RECEIVER_HEIGHT || heightAbove > reachUnits)
			return 0.0.xxx;

		float2 panOffset = fallbackFlowDir * (SharedData::Timer * fallbackFlowSpeed * 0.45);

		// Acceptance first, on the tilted normal at the primary water point. Pattern loads run only for receivers some light can light.
		float2 primaryWpos = worldPosition.xy - primaryReflected.xy * (heightAbove / primaryReflected.z);
		float2 waterUV;
		float3 waterNormal = ComputeWaterNormalAt(primaryWpos, src.flowDir, src.flowSpeed, src.flowIsExact, waterUV);

		bool anyAccept = LightAccepts(sunLight, hasSun, waterNormal, worldNormal, heightAbove, reachUnits) ||
		                 LightAccepts(masserLight, hasMasser, waterNormal, worldNormal, heightAbove, reachUnits) ||
		                 LightAccepts(secundaLight, hasSecunda, waterNormal, worldNormal, heightAbove, reachUnits);
		if (!anyAccept)
			return 0.0.xxx;

		// One pattern sample at the primary light's water point, reused for every light.
		// Secondary lights keep their own colour, weight, fade, and acceptance.
		float3 patternColor = SampleCausticsPattern(
			waterUV, waterNormal,
			heightAbove / primaryReflected.z,
			src.flowSpeed, src.flowStrength, panOffset,
			primaryLight.blurMultiplier, primaryLight.dispersionMultiplier);

		float3 sunTerm = 0.0.xxx;
		if (hasSun) {
			sunTerm = CausticsLightTerm(patternColor, waterNormal, worldNormal, heightAbove, reachUnits, sunLight);

			float3 sunFlatR = reflect(sunLight.direction, float3(0.0, 0.0, 1.0));
			if (sunFlatR.z > 0.05) {
				float3 sunPos = worldPosition - sunFlatR * (heightAbove / sunFlatR.z);
				outSunWaterPos = float3(sunPos.xy, src.waterZ);
			}
		}
		outSunTerm = sunTerm * SHORE_STRENGTH;

		float3 total = 0.0.xxx;
		if (hasMasser)
			total += CausticsLightTerm(patternColor, waterNormal, worldNormal, heightAbove, reachUnits, masserLight);
		if (hasSecunda)
			total += CausticsLightTerm(patternColor, waterNormal, worldNormal, heightAbove, reachUnits, secundaLight);

		return total * SHORE_STRENGTH;
	}

	// World-space only. The composite applies the sun shadow.
	float3 ComputePointLightCaustics(float3 worldPosition, float3 worldNormal)
	{
		// Reflected light travels upward, so up-facing receivers cannot receive it.
		if (worldNormal.z > 0.1)
			return 0.0.xxx;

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
				if (L.z <= surfaceZ || surfaceZ < L.z - reach || P.z - surfaceZ < MIN_RECEIVER_HEIGHT)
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
				light.blurMultiplier = 1.0;
				light.dispersionMultiplier = 1.0;

				if (dot(light.color, float3(0.2126, 0.7152, 0.0722)) < 0.01)
					continue;

				// Acceptance on the tilted normal first. Pattern loads run only when this pair can light the receiver.
				float2 waterUV;
				float3 waterNormal = ComputeWaterNormalAt(W.xy - FrameBuffer::CameraPosAdjust.xy, flowDir, flowSpeed, false, waterUV);
				float acceptFade;
				if (CausticsAcceptance(reflect(light.direction, waterNormal), worldNormal, P.z - surfaceZ, reach * 2.0, acceptFade) <= 0.0)
					continue;

				const float flatRayLength = (P.z - surfaceZ) / max(-light.direction.z, 0.05);
				float3 patternColor = SampleCausticsPattern(waterUV, waterNormal, flatRayLength, flowSpeed, 1.0, panOffset, 1.0, 1.0);
				total += CausticsLightTerm(patternColor, waterNormal, worldNormal, P.z - surfaceZ, reach * 2.0, light);
			}
		}

		return total * SHORE_STRENGTH;
	}
}
