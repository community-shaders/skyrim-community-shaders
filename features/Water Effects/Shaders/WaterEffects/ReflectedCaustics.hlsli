// Reflected shoreline caustics. Included by the standalone caustics compute shaders.
// Callers include Common/SharedData.hlsli and Common/FrameBuffer.hlsli before this file.

SamplerState SampColorSampler : register(s2);

// Per-frame caustics data. Every tunable value is baked in this file.
cbuffer ShoreCausticsParams : register(b1)
{
	// x = flowmap width, y = height, z = offsetX, w = offsetY
	float4 ShoreCausticsFlowMap;
	// x = sun shadow bound, y = world-locked data bound (both 0/1); z,w are layout padding
	float4 ShoreCausticsFrame;
	// x = occluder BVH ready (0/1), y = triangle count, z = node count, w = padding
	float4 ShoreBvhParams;
	// xyz = world origin of quantized BVH bounds; w is padding
	float4 ShoreBvhOrigin;
	// xyz = world size of one quantized BVH bound step; w is padding
	float4 ShoreBvhStep;
};

struct ShorePointLightSurfacePair
{
	// x = surface centre X, y = centre Y, z = half extent X, w = half extent Y
	float4 Surface;
	// Local X axis (xy) and local Y axis (zw) in world XY for oriented rectangles.
	float4 Rotation;
	// x = absolute surface Z, y = light height above surface, z = kind, w = 1 / light height
	float4 Params;
	// xy = surface plane scroll velocity in world XY units per second; zw are padding
	float4 Velocity;
};

// b7. Absolute world space; the shader adds CameraPosAdjust.
cbuffer ShorePointLightParams : register(b7)
{
	// x = active light count, y = active surface count, z = total active pair count
	float4 ShorePointCounts;
	// xyz = light position, w = reach
	float4 ShorePointLight[4];
	// xyz = linear colour times fade, w = luminance of xyz
	float4 ShorePointLightColor[4];
	// x = surface centre X, y = centre Y, z = half extent X, w = half extent Y
	float4 ShorePointSurface[8];
	// One absolute water surface Z per component.
	float ShorePointSurfaceHeights[8];
	// Per-surface kind: 0 = rectangle (bounds are half extents), 1 = disc (bounds.z == bounds.w == radius),
	// 2 = oriented rectangle (bounds are LOCAL half extents).
	float ShorePointSurfaceKinds[8];
	// Per oriented surface: local X axis (xy) and local Y axis (zw) in world XY.
	float4 ShorePointSurfaceRot[8];
	// Per light: number of reachable surface pairs written to ShorePointPairs.
	float4 ShorePointPairCounts;
	// Pairs for light i start at i * 8.
	ShorePointLightSurfacePair ShorePointPairs[32];
};

// Direct sunlight at the water point: 1 lit, 0 shadowed.
Texture2DArray<float4> ShoreShadowMap : register(t23);
SamplerComparisonState ShoreShadowSampler : register(s3);

struct ShoreDirShadowLightData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
};
StructuredBuffer<ShoreDirShadowLightData> ShoreShadowLights : register(t98);

float ShoreDirectionalShadow(float3 positionWS)
{
	// No shadow data: assume lit.
	if (ShoreCausticsFrame.x < 0.5)
		return 1.0;
	if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
		return 1.0;

	ShoreDirShadowLightData data = ShoreShadowLights[0];
	float3 absolutePositionWS = positionWS + FrameBuffer::CameraPosAdjust.xyz;

	// Cascade by linear view depth, like Skylighting probes (UpdateProbesCS.hlsl).
	// A containment-first pick can sample a neighbouring cascade slice for a point
	// outside that slice. positionWS is camera-relative, as GetShadowDepth expects.
	const float shadowMapDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionWS));
	if (shadowMapDepth >= data.EndSplitDistances.y)
		return 1.0;

	uint cascade = shadowMapDepth >= data.EndSplitDistances.x ? 1u : 0u;
	float3 positionLS = mul(data.ShadowProj[cascade], float4(absolutePositionWS, 1.0)).xyz;
	bool inside = all(positionLS.xy > 0.0) && all(positionLS.xy < 1.0) && positionLS.z > 0.0 && positionLS.z < 1.0;
	if (!inside && cascade == 0u) {
		cascade = 1u;
		positionLS = mul(data.ShadowProj[cascade], float4(absolutePositionWS, 1.0)).xyz;
		inside = all(positionLS.xy > 0.0) && all(positionLS.xy < 1.0) && positionLS.z > 0.0 && positionLS.z < 1.0;
	}
	if (!inside)
		return 1.0;

	const float compareDepth = positionLS.z - 0.0015;
	const float shadow = ShoreShadowMap.SampleCmpLevelZero(ShoreShadowSampler, float3(positionLS.xy, cascade), compareDepth);

	const float fade = saturate(shadowMapDepth / max(data.EndSplitDistances.y, 1.0));
	const float fadeFactor = 1.0 - pow(fade * fade, 8.0);
	return lerp(1.0, shadow, fadeFactor);
}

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

// Flowmap layout matches Water.hlsl: RG = flow direction (0.5 = still), B = flow scale,
// A = flow speed. Cell rows are bottom-up, so V subtracts the fractional row.
bool SampleFlowmap(float2 absoluteWorldXY, out float4 flow)
{
	flow = 0.0.xxxx;

	float2 uv = 0.0;
	if (!GetFlowmapUV(absoluteWorldXY, uv))
		return false;

	// Sample mip 5 at the cell centre: the 32x32 flow texels of one cell average into four
	// mip-5 texels, and bilinear sampling at the centre returns their average. That makes the
	// flow direction/speed constant across the cell, so pattern drift is a pure translation
	// and cannot shear the caustic projection.
	flow = ShoreFlowMap.SampleLevel(ShoreFlowMapSampler, uv, 5.0);
	return true;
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

// Mask slot and texel for an absolute world point. Shared by the heightfield, velocity, and
// per-cell record lookups so they compute the cell math once per point.
void GetWaterMaskTexel(float2 absoluteWorldXY, out int2 slot, out int2 texel)
{
	float2 cellUV = absoluteWorldXY / 4096.0;
	float2 cell = floor(cellUV);
	float2 fracUV = cellUV - cell;

	// Must match MaskSlotOf on the CPU, negative cells included.
	slot = int2(cell) & 31;
	texel = slot * 64 + min(int2(fracUV * 64.0), 63);
}

bool TryGetWaterSurfaceZ(float2 absoluteWorldXY, out float waterZAbsolute)
{
	waterZAbsolute = 0.0;

	int2 slot, texel;
	GetWaterMaskTexel(absoluteWorldXY, slot, texel);
	float surfaceZ = ShoreWaterHeightfield.Load(int3(texel, 0));
	if (surfaceZ <= SHORE_NO_WATER_HEIGHT)
		return false;

	waterZAbsolute = surfaceZ;
	return true;
}

// Per-cell water plane velocity (world XY units per second) stored beside the heightfield mask.
Texture2D<float2> ShoreWaterVelocity : register(t104);

// Per-cell record: .x = water height, .y = tile state: 0 not built, 1 built unknown, 2 built dry, 3 built with water.
Texture2D<float2> ShoreWaterHeight : register(t76);

float2 GetWaterVelocity(float2 absoluteWorldXY)
{
	if (ShoreCausticsFrame.y < 0.5)
		return float2(0.0, 0.0);
	int2 slot, texel;
	GetWaterMaskTexel(absoluteWorldXY, slot, texel);
	if (ShoreWaterHeight.Load(int3(slot, 0)).y <= 0.5)
		return float2(0.0, 0.0);
	return ShoreWaterVelocity.Load(int3(texel, 0));
}

struct ShoreBvhTri
{
	float4 a;   // xyz = vertex a
	float4 e1;  // xyz = b - a
	float4 e2;  // xyz = c - a
};

// Stackless preorder node, 16 bytes. data.x/y/z pack quantized bounds per axis:
// low 16 bits = qMin, high 16 bits = qMax. data.w high bit = leaf; internal nodes keep
// the escape index in the low bits, and leaves keep triangle start (bits 3..) and count
// (bits 0..2). A leaf escape is implicit: cur + 1.
struct ShoreBvhNode
{
	uint4 data;
};

StructuredBuffer<ShoreBvhTri> ShoreBvhTris : register(t107);
StructuredBuffer<ShoreBvhNode> ShoreBvhNodes : register(t108);

static const float SHORE_BVH_EPSILON = 2.0;  // Units. Ignores hits at the start and end of a leg.
// Emitters are wrapped in their own mesh: the torch handle and flame, fire-pit logs, a sconce frame.
// Those triangles surround the bulb, so the first part of every leg lies inside them and would block
// the whole path. Skip that part. An occluder this close to a lamp casts no usable shadow anyway.
static const float SHORE_BVH_LIGHT_PAD = 32.0;  // Units (about 0.45 m).
// Receivers are reconstructed from depth, so their own triangle can be hit a few units early.
static const float SHORE_BVH_RECEIVER_PAD = 8.0;  // Units (about 0.11 m).
// Long enough to pass through the bound occluder set around the camera from any visible water point.
static const float SHORE_BVH_SUN_LENGTH = 8192.0;  // Units (about 117 m).

// True when any occluder triangle lies between from and to. Fails open when no BVH is bound.
// startPad and endPad trim the leg, in units, at the source and the destination.
// When endNormal is supplied, hits inside the receiver pad still block unless they lie on the
// receiver's own surface (parallel normal). This stops solid ground near a wall from acting
// as a transparent floor over hidden water.
bool ShoreBvhSegmentBlocked(float3 from, float3 to, float startPad = SHORE_BVH_EPSILON, float endPad = SHORE_BVH_EPSILON, float3 endNormal = float3(0.0, 0.0, 0.0))
{
	if (ShoreBvhParams.x < 0.5)
		return false;

	const float3 d = to - from;
	const float len = length(d);
	if (len < startPad + endPad + 1.0)
		return false;
	const float3 dir = d / len;
	const bool checkEndNormal = dot(endNormal, endNormal) > 0.5;
	const bool parallelX = abs(dir.x) < 1e-6;
	const bool parallelY = abs(dir.y) < 1e-6;
	const bool parallelZ = abs(dir.z) < 1e-6;
	const float invX = parallelX ? 0.0 : 1.0 / dir.x;
	const float invY = parallelY ? 0.0 : 1.0 / dir.y;
	const float invZ = parallelZ ? 0.0 : 1.0 / dir.z;
	// Conservative node range: extend past the requested segment by a scale-aware epsilon so
	// slab rounding and near-parallel triangle tests do not lose intersections.
	const float mag = max(max(max(abs(len), abs(from.x)), max(abs(from.y), abs(from.z))),
		max(max(abs(to.x), abs(to.y)), abs(to.z)));
	const float pruneEps = 0.25 + 32.0 * 1.1920929e-7 * mag;
	const float lastAccepted = checkEndNormal ? max(len - endPad, len + 0.5) : (len - endPad);
	const float tLo = min(0.0, startPad) - pruneEps;
	const float tHi = max(len, lastAccepted) + pruneEps;
	const float maxT = checkEndNormal ? len + 0.5 : (len - endPad);

	uint cur = 0;
	const uint nodeCount = (uint)ShoreBvhParams.z;
	while (cur < nodeCount) {
		const ShoreBvhNode node = ShoreBvhNodes[cur];
		const uint meta = node.data.w;
		const bool isLeaf = (meta & 0x80000000u) != 0;
		const uint escape = isLeaf ? cur + 1 : (meta & 0x7fffffffu);
		const float3 qMin = float3(float(node.data.x & 0xffffu), float(node.data.y & 0xffffu), float(node.data.z & 0xffffu));
		const float3 qMax = float3(float(node.data.x >> 16), float(node.data.y >> 16), float(node.data.z >> 16));
		const float3 mn = mad(qMin, ShoreBvhStep.xyz, ShoreBvhOrigin.xyz);
		const float3 mx = mad(qMax, ShoreBvhStep.xyz, ShoreBvhOrigin.xyz);

		// Per-axis slab test with exact parallel handling. Replacing near-zero direction
		// components with an epsilon adds artificial travel and can cull thin node slabs
		// before a real hit. Parallel axes only test containment against the padded range.
		float tNearX, tFarX;
		if (parallelX) {
			if (from.x < mn.x - pruneEps || from.x > mx.x + pruneEps) {
				cur = escape;
				continue;
			}
			tNearX = -1.0e30;
			tFarX = 1.0e30;
		} else {
			const float a = (mn.x - from.x) * invX;
			const float b = (mx.x - from.x) * invX;
			tNearX = min(a, b);
			tFarX = max(a, b);
		}
		float tNearY, tFarY;
		if (parallelY) {
			if (from.y < mn.y - pruneEps || from.y > mx.y + pruneEps) {
				cur = escape;
				continue;
			}
			tNearY = -1.0e30;
			tFarY = 1.0e30;
		} else {
			const float a = (mn.y - from.y) * invY;
			const float b = (mx.y - from.y) * invY;
			tNearY = min(a, b);
			tFarY = max(a, b);
		}
		float tNearZ, tFarZ;
		if (parallelZ) {
			if (from.z < mn.z - pruneEps || from.z > mx.z + pruneEps) {
				cur = escape;
				continue;
			}
			tNearZ = -1.0e30;
			tFarZ = 1.0e30;
		} else {
			const float a = (mn.z - from.z) * invZ;
			const float b = (mx.z - from.z) * invZ;
			tNearZ = min(a, b);
			tFarZ = max(a, b);
		}
		const float tMin = max(max(tNearX, tNearY), tNearZ);
		const float tMax = min(min(tFarX, tFarY), tFarZ);
		if (tMax < max(tMin - pruneEps, tLo) || tMin > tHi) {
			cur = escape;
			continue;
		}

		if (isLeaf) {
			const uint triStart = (meta & 0x7fffffffu) >> 3;
			const uint triCount = meta & 7u;
			for (uint k = 0; k < triCount; ++k) {
				const ShoreBvhTri tri = ShoreBvhTris[triStart + k];
				const float3 e1 = tri.e1.xyz;
				const float3 e2 = tri.e2.xyz;
				const float3 p = cross(dir, e2);
				const float det = dot(e1, p);
				if (abs(det) < 1e-9)
					continue;
				const float inv = 1.0 / det;
				const float3 s = from - tri.a.xyz;
				const float u = dot(s, p) * inv;
				if (u < 0.0 || u > 1.0)
					continue;
				const float3 q = cross(s, e1);
				const float t = dot(e2, q) * inv;
				if (t <= startPad || (checkEndNormal ? t > maxT : t >= maxT))
					continue;
				const float v = dot(dir, q) * inv;
				if (v < 0.0 || u + v > 1.0)
					continue;
				if (t < len - endPad)
					return true;
				if (checkEndNormal && t <= len + 0.5) {
					const float3 triN = cross(e1, e2);
					const float triLen = length(triN);
					if (triLen > 1e-9 && abs(dot(triN, endNormal)) < 0.5 * triLen)
						return true;
				}
			}
			cur = escape;
		} else {
			cur = cur + 1;
		}
	}
	return false;
}

static const float SHORE_HEIGHT_UNQUERIED = -3.35e38;  // at or below: slot not queried

// A built tile is authoritative. Otherwise record height + flowmap presence.
// cellDataValid and tileValid report what the per-cell record said, so the caller can tell a
// dry built tile (authoritative) from missing cell data without re-reading the texture.
bool TryGetWaterAt(float2 absoluteWorldXY, out float waterZAbsolute, out bool cellDataValid, out bool tileValid)
{
	waterZAbsolute = 0.0;
	cellDataValid = false;
	tileValid = false;

	if (ShoreCausticsFrame.y < 0.5)
		return false;

	int2 slot, texel;
	GetWaterMaskTexel(absoluteWorldXY, slot, texel);
	float2 heightValidity = ShoreWaterHeight.Load(int3(slot, 0));
	if (heightValidity.x <= SHORE_HEIGHT_UNQUERIED)
		return false;
	cellDataValid = true;

	const float cellZAbsolute = heightValidity.x;
	tileValid = heightValidity.y > 0.5;
	if (tileValid) {
		const uint tileState = (uint)(heightValidity.y + 0.5);
		if (tileState == 2u)
			return false;
		float surfaceZ = ShoreWaterHeightfield.Load(int3(texel, 0));
		if (surfaceZ <= SHORE_NO_WATER_HEIGHT)
			return false;
		waterZAbsolute = surfaceZ;
		return true;
	}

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

// A built tile is authoritative: reject when its texel is dry or far from the expected plane.
bool BuiltTileRejectsPoint(float2 absoluteWorldXY, float surfaceZ)
{
	if (ShoreCausticsFrame.y < 0.5)
		return false;

	int2 slot, texel;
	GetWaterMaskTexel(absoluteWorldXY, slot, texel);
	float2 heightValidity = ShoreWaterHeight.Load(int3(slot, 0));
	if (heightValidity.x <= SHORE_HEIGHT_UNQUERIED || !(heightValidity.y > 0.5))
		return false;
	const uint tileState = (uint)(heightValidity.y + 0.5);
	if (tileState == 2u)
		return true;

	float texelZAbsolute = ShoreWaterHeightfield.Load(int3(texel, 0));
	return texelZAbsolute <= SHORE_NO_WATER_HEIGHT || abs(texelZAbsolute - surfaceZ) > 8.0;
}

namespace WaterEffects
{
	static const float NO_WATER_SENTINEL = -2147483648.0;  // INT_MIN, matches SharedData::GetWaterData .w

	static const float SHORE_STRENGTH = 0.5;
	static const float SHORE_REACH_METRES = 20;  // maximum reflected ray length
	static const float SHORE_DISTANCE_BLUR = 10.0;
	static const float SHORE_EDGE_SOFTNESS = 1.5;
	static const float SHORE_WOBBLE = 2.5;
	static const float SHORE_MOON_STRENGTH = 0.5;
	static const float SHORE_NOON_FADE = 0.5;
	static const float2 SHORE_FALLBACK_FLOW_DIR = float2(1.0, 0.0);  // fallback current along +X

	static const float BLUR_METRES_PER_MIP = 20.0;
	static const float MAX_BLUR_MIP = 3.0;
	static const float MAX_SCREEN_MIP = 4.0;
	static const float CAUSTICS_TEXELS = 256.0;
	static const float CAUSTICS_UV_SCALE = 0.005;
	static const float MIN_RECEIVER_HEIGHT = 12.0;  // ~17 cm, stops the surface lighting itself
	static const float TWO_PI = 6.283185307179586;
	static const float INV_TWO_PI = 0.15915494309189535;

	// GPU sin/cos lose accuracy for large phases. Reduce to one turn first; the result is
	// phase-continuous in world space and stays accurate far from the world origin.
	float SinReduced(float phase)
	{
		return sin(frac(phase * INV_TWO_PI) * TWO_PI);
	}

	float CosReduced(float phase)
	{
		return cos(frac(phase * INV_TWO_PI) * TWO_PI);
	}

	float2 SinReduced(float2 phase)
	{
		return sin(frac(phase * INV_TWO_PI) * TWO_PI);
	}

	// direction points FROM the light TO the surface.
	struct CausticsLight
	{
		float3 direction;
		float3 color;
		float3 flatR;  // reflect(direction, up), shared by the facing precheck and flat trace
		float weight;
		float blurMultiplier;
	};

	struct WaterSource
	{
		float waterZ;
		float2 flowDir;
		float flowSpeed;
		bool flowIsExact;
		float2 flowPointAbs;
	};

	struct FlowSample
	{
		float2 dir;
		float speed;
		bool exact;
	};

	FlowSample SampleWaterFlow(float2 absoluteWorldXY, float2 fallbackDir, float fallbackSpeed)
	{
		FlowSample result = { fallbackDir, fallbackSpeed, false };
		if (ShoreCausticsFlowMap.x <= 0.0 || ShoreCausticsFlowMap.y <= 0.0)
			return result;

		float4 flow;
		const float2 cell = floor(absoluteWorldXY / 4096.0);
		if (!SampleFlowmap((cell + 0.5) * 4096.0, flow))
			return result;
		// An empty flow-map tile is all zeroes; keep the fallback current instead of treating it as still water.
		if (max(flow.w, flow.z) <= 0.005)
			return result;

		// Blue is the flow normal scale, not speed; alpha drives the scroll rate.
		const float flowScale = sqrt(max(1.01 - flow.z, 0.01));
		result.speed = fallbackSpeed * saturate(flow.w) / max(flowScale, 0.1);

		const float2 decoded = flow.xy * 2.0 - 1.0;
		const float mapLen = length(decoded);
		if (mapLen > 0.05) {
			// Water.hlsl moves the flow pattern toward (d.x east, d.y north).
			result.dir = decoded / mapLen;
			result.exact = true;
		}
		return result;
	}

	bool SurfaceContainsValues(float4 bounds, float kind, float4 rot, float2 worldXY)
	{
		const float2 d = worldXY - bounds.xy;
		if (kind > 1.5) {
			const float2 local = float2(dot(d, rot.xy), dot(d, rot.zw));
			return abs(local.x) <= bounds.z && abs(local.y) <= bounds.w;
		}
		if (kind > 0.5)
			return dot(d, d) <= bounds.z * bounds.z;
		return abs(d.x) <= bounds.z && abs(d.y) <= bounds.w;
	}

	// Same containment test before dividing by the projection denominator D:
	// W - bounds.xy = q / D, q = (L - bounds.xy) * D + lightAbove * (P - L).
	bool SurfaceContainsScaled(float4 bounds, float kind, float4 rot, float2 q, float denom)
	{
		bool inside = false;
		// Most water surfaces are axis-aligned rects or discs; branch on kind so oriented-rect
		// rotation loads and dot products are skipped for them.
		[branch] if (kind > 1.5)
		{
			const float2 local = float2(dot(q, rot.xy), dot(q, rot.zw));
			inside = abs(local.x) <= bounds.z * denom && abs(local.y) <= bounds.w * denom;
		}
		else
		{
			[branch] if (kind > 0.5)
			{
				const float r = bounds.z * denom;
				inside = dot(q, q) <= r * r;
			}
			else
			{
				inside = abs(q.x) <= bounds.z * denom && abs(q.y) <= bounds.w * denom;
			}
		}
		return inside;
	}

	bool SurfaceContains(int surfaceIndex, float2 worldXY)
	{
		return SurfaceContainsValues(ShorePointSurface[surfaceIndex], ShorePointSurfaceKinds[surfaceIndex],
			ShorePointSurfaceRot[surfaceIndex], worldXY);
	}

	// Absolute point required: a camera-relative one drifts with the camera.
	float2 LocalFlowDirection(float2 absoluteWaterXY, float2 baseDir, float time)
	{
		float angle = SinReduced(dot(absoluteWaterXY, float2(0.0011, 0.0007)) + time * 0.035) * 0.1 +
		              SinReduced(dot(absoluteWaterXY, float2(-0.0006, 0.0014)) - time * 0.023) * 0.07;
		float s, c;
		sincos(angle, s, c);
		return float2(baseDir.x * c - baseDir.y * s, baseDir.x * s + baseDir.y * c);
	}

	float CausticsHash(int2 cell)
	{
		uint h = uint(cell.x) * 0x9e3779b9u ^ uint(cell.y) * 0x85ebca6bu;
		h ^= h >> 16;
		h *= 0x7feb352du;
		h ^= h >> 15;
		h *= 0x846ca68bu;
		h ^= h >> 16;
		return float(h & 0x00ffffffu) * (1.0 / 16777216.0);
	}

	float CausticsValueNoise(float2 p)
	{
		float2 floorP = floor(p);
		int2 i = int2(floorP);
		float2 f = p - floorP;
		float2 u = f * f * (3.0 - 2.0 * f);
		float a = CausticsHash(i);
		float b = CausticsHash(i + int2(1, 0));
		float c = CausticsHash(i + int2(0, 1));
		float d = CausticsHash(i + int2(1, 1));
		return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
	}

	float CausticsNoise(float2 patternUV)
	{
		// One value-noise octave is enough modulation over the caustics texture; the second
		// octave cost four more hashes per accepted light pair without a visible gain.
		return CausticsValueNoise(patternUV * 12.0);
	}

	float3 GetWaterNormal(float2 waterPos, float2 flowDir, float flowSpeed, float time)
	{
		float2 flowPerp = float2(-flowDir.y, flowDir.x);
		float phaseA = dot(waterPos, flowDir) * 6.2831853 + time * 2.0;
		float phaseB = dot(waterPos, flowPerp) * 4.7123890 + time * 2.6;

		float2 slope = flowDir * (SinReduced(phaseA) * 0.12) + flowPerp * (CosReduced(phaseB) * 0.12);
		slope *= max(saturate(flowSpeed), 0.25) * SHORE_WOBBLE;

		return float3(slope, 1.0) * rsqrt(dot(slope, slope) + 1.0);
	}

	// Exact placed-water plane test against the snapshot rectangles in b7. Used when the heightfield path misses
	// (placed basins in dry cells) and to verify the re-traced point.
	bool TryRectWaterPoint(float3 worldPosition, float3 reflectedDir, out float3 outWaterPos, out float waterZ)
	{
		const int surfaceCount = (int)ShorePointCounts.y;
		const float3 P = worldPosition + FrameBuffer::CameraPosAdjust.xyz;
		for (int j = 0; j < surfaceCount; ++j) {
			const float surfaceZ = ShorePointSurfaceHeights[j];
			const float h = P.z - surfaceZ;
			if (h < 0.0)
				continue;
			const float3 absPoint = P - reflectedDir * (h / reflectedDir.z);
			if (!SurfaceContains(j, absPoint.xy))
				continue;
			// Built tile is authoritative: a dry texel vetoes the rectangle. Rectangle fills only data gaps.
			// Small entries skip the veto: their bounds are mesh-fitted, and texel centres there hit rim geometry.
			const float4 bounds = ShorePointSurface[j];
			if (bounds.z >= 128.0 && bounds.w >= 128.0 && BuiltTileRejectsPoint(absPoint.xy, surfaceZ))
				continue;
			outWaterPos = absPoint - FrameBuffer::CameraPosAdjust.xyz;
			waterZ = surfaceZ - FrameBuffer::CameraPosAdjust.z;
			return true;
		}
		return false;
	}

	// Traces to the water point and requires it to be water. World-addressed only.
	// estimatedWaterZ is the receiver cell's water height; the sentinel means the cell has no water data.
	bool ResolveWaterSource(
		float3 worldPosition,
		float3 reflectedDir,
		float estimatedWaterZ,
		float2 fallbackFlowDir,
		float fallbackFlowSpeed,
		out WaterSource src)
	{
		src.waterZ = estimatedWaterZ;
		src.flowDir = fallbackFlowDir;
		src.flowSpeed = fallbackFlowSpeed;
		src.flowIsExact = false;
		src.flowPointAbs = float2(0.0, 0.0);

		if (reflectedDir.z <= 0.05)
			return false;

		float waterZ = NO_WATER_SENTINEL;
		float3 waterPos = worldPosition;

		const bool hasCellWater = estimatedWaterZ > NO_WATER_SENTINEL / 2.0;
		const bool worldLocked = ShoreCausticsFrame.y > 0.5;
		const bool hasFlowmap = ShoreCausticsFlowMap.x > 0.0 && ShoreCausticsFlowMap.y > 0.0;

		if (!hasCellWater) {
			// No cell water level: placed surfaces resolve exactly through the snapshot rectangles.
			if (!TryRectWaterPoint(worldPosition, reflectedDir, waterPos, waterZ))
				return false;
		} else {
			float heightAbove = worldPosition.z - estimatedWaterZ;
			if (heightAbove < 0.0)
				return false;

			// First guess only: a dry cell height can be far off.
			waterPos = worldPosition - reflectedDir * (heightAbove / reflectedDir.z);

			if (worldLocked) {
				// One lookup at the first projected point, then one re-trace on the loaded height.
				// The loaded height is a real surface height, so on a flat surface the re-traced point lies on the same plane.
				// The re-traced point is verified by a second lookup; a corrected plane is re-traced and
				// verified by a final lookup. A miss falls back to the exact b7 rectangle test.
				float surfaceZAbsolute = 0.0;
				bool cellDataValid = false;
				bool tileValid = false;
				const bool found = TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, surfaceZAbsolute, cellDataValid, tileValid);
				if (!found) {
					// A dry texel at the estimated plane only rules out water at that provisional height.
					// Placed surfaces can sit at another height, so still try exact rectangles; the
					// rectangle test applies the built-tile veto at the actual intersection.
					if (!TryRectWaterPoint(worldPosition, reflectedDir, waterPos, waterZ))
						return false;
				} else {
					waterZ = surfaceZAbsolute - FrameBuffer::CameraPosAdjust.z;

					const float retraceHeightAbove = worldPosition.z - waterZ;
					if (retraceHeightAbove < 0.0)
						return false;
					waterPos = worldPosition - reflectedDir * (retraceHeightAbove / reflectedDir.z);

					float verifyZAbsolute;
					bool verifyCellDataValid, verifyTileValid;
					if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, verifyZAbsolute, verifyCellDataValid, verifyTileValid)) {
						// Dry at the re-traced point (e.g. inside the basin stairs). The rectangle fallback must not override this.
						return false;
					} else if (abs(verifyZAbsolute - surfaceZAbsolute) > 1.0) {
						waterZ = verifyZAbsolute - FrameBuffer::CameraPosAdjust.z;

						const float correctedHeightAbove = worldPosition.z - waterZ;
						if (correctedHeightAbove < 0.0)
							return false;
						waterPos = worldPosition - reflectedDir * (correctedHeightAbove / reflectedDir.z);

						float finalZAbsolute;
						bool finalCellDataValid, finalTileValid;
						if (!TryGetWaterAt(waterPos.xy + FrameBuffer::CameraPosAdjust.xy, finalZAbsolute, finalCellDataValid, finalTileValid))
							return false;
						if (abs(finalZAbsolute - verifyZAbsolute) > 1.0)
							return false;
					}
				}
			} else if (hasFlowmap) {
				// Pre-heightfield fallback: flowmap proves presence, grid gives height. One presence check, one re-trace.
				if (!HasExposedWater(waterPos.xy + FrameBuffer::CameraPosAdjust.xy))
					return false;

				float4 cellData = SharedData::GetWaterData(waterPos);
				if (cellData.w <= NO_WATER_SENTINEL / 2.0)
					return false;
				waterZ = cellData.w;

				const float flowHeightAbove = worldPosition.z - waterZ;
				if (flowHeightAbove < 0.0)
					return false;
				waterPos = worldPosition - reflectedDir * (flowHeightAbove / reflectedDir.z);
			}
		}

		if (waterZ <= NO_WATER_SENTINEL / 2.0)
			return false;

		// Flow is sampled by the caller after the pattern early-out.
		src.waterZ = waterZ;
		src.flowPointAbs = waterPos.xy + FrameBuffer::CameraPosAdjust.xy;
		return true;
	}

	// Tilted water normal at one absolute water point, with no texture loads. Callers run the
	// acceptance test on it before paying for pattern samples.
	float3 ComputeWaterNormalAtAbsolute(
		float2 absoluteWaterXY,
		float2 flowDir,
		float flowSpeed,
		bool flowIsExact,
		out float2 waterUV)
	{
		const float time = SharedData::Timer;
		waterUV = absoluteWaterXY * 0.005;
		float2 localFlow = flowIsExact ? flowDir : LocalFlowDirection(absoluteWaterXY, flowDir, time);
		return GetWaterNormal(waterUV, localFlow, flowSpeed, time);
	}

	float3 ComputeWaterNormalAt(
		float2 waterPoint,
		float2 flowDir,
		float flowSpeed,
		bool flowIsExact,
		out float2 waterUV)
	{
		return ComputeWaterNormalAtAbsolute(waterPoint + FrameBuffer::CameraPosAdjust.xy, flowDir, flowSpeed, flowIsExact, waterUV);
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

	// Compute shaders have no implicit derivatives, so estimate the caustic texture footprint from
	// the receiver distance, projection scale, and surface facing. horizontalScale and traceShear
	// describe the receiver-to-water mapping (dWaterXY = horizontalScale * dP.xy + traceShear * dP.z),
	// so grazing projections onto vertical walls raise the mip instead of aliasing into stripes.
	float CausticsScreenMip(float3 worldPosition, float3 worldNormal, float horizontalScale, float2 traceShear)
	{
		const float distanceToCamera = length(worldPosition);
		if (distanceToCamera <= 1e-3)
			return 0.0;
		const float2 projScale = max(abs(float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1])), 1e-4);
		const float2 renderSize = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, 1.0);
		const float pixelAngle = max(2.0 / (projScale.x * renderSize.x), 2.0 / (projScale.y * renderSize.y));
		const float facing = max(abs(dot(worldNormal, worldPosition / distanceToCamera)), 0.25);
		const float footprintUnits = distanceToCamera * pixelAngle / facing;

		// Maximum water-plane UV displacement per unit receiver displacement in the surface plane.
		const float3 n = worldNormal;
		const float3 refAxis = abs(n.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		const float3 tangent = normalize(cross(n, refAxis));
		const float3 bitangent = cross(n, tangent);
		const float2 waterT = horizontalScale * tangent.xy + traceShear * tangent.z;
		const float2 waterB = horizontalScale * bitangent.xy + traceShear * bitangent.z;
		const float waterStretch = max(length(waterT), length(waterB));

		const float footprintTexels = footprintUnits * waterStretch * CAUSTICS_UV_SCALE * CAUSTICS_TEXELS;
		return log2(max(footprintTexels, 1.0));
	}

	// Pattern at one water point. Light-independent given the point, so callers sample once and reuse it per light.
	// The velocity is the water form's actual normal-layer scroll speed (world units/second); converting it
	// to caustic UV space gives a single rigid translation per water surface.
	float3 SampleCausticsPattern(
		float2 waterUV,
		float rayLength,
		float2 panOffset,
		float blurMultiplier,
		float screenMip)
	{
		const float time = SharedData::Timer;

		// One sine wave pair replaces the four-trig wobble; same amplitude envelope, visibly
		// indistinguishable at caustic scale.
		float2 wobble = SinReduced(waterUV.yx * float2(3.1, 2.7) + float2(time * 1.7, -time * 1.3));
		// Wrap the tiled coordinates before sampling: subtracting a large world or timer offset
		// loses the fractional texture position and turns the pattern into aliased glitter.
		float2 uvHigh = frac(waterUV) + wobble * (0.045 * SHORE_WOBBLE) - frac(panOffset);
		uvHigh -= floor(uvHigh);
		float distanceMetres = rayLength * (1.0 / METRES_TO_UNITS);
		float mip = min(distanceMetres * SHORE_DISTANCE_BLUR * blurMultiplier / BLUR_METRES_PER_MIP, MAX_BLUR_MIP);
		mip = clamp(max(mip, screenMip), 0.0, MAX_SCREEN_MIP);

		// One gray tap instead of three chromatic taps. The colored separation was tiny at caustic
		// scale and cost two extra texture samples per accepted pair.
		const float sample = WaterCaustics.SampleLevel(SampColorSampler, uvHigh, mip).x;
		const float raw = max(0.0, sample * 4.0 - 1.0);  // neutral level is 0.25
		if (raw <= 0.0)
			return 0.0.xxx;  // zero pattern: callers skip occlusion and noise entirely
		return raw.xxx * (0.35 + 1.3 * CausticsNoise(waterUV));
	}

	bool MakeCausticsLight(float3 toLight, float3 color, float noonFade, out CausticsLight light, out float score)
	{
		light.direction = 0.0.xxx;
		light.color = 0.0.xxx;
		light.flatR = 0.0.xxx;
		light.weight = 0.0;
		light.blurMultiplier = 1.0;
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
		light.flatR = reflect(dir, float3(0.0, 0.0, 1.0));
		light.weight = saturate(1.0 - saturate(noonFade) * elevation * elevation);
		score = luminance * light.weight;
		return true;
	}

	// Flat-water facing pre-check with a tilt margin. The exact tilted test runs per light below.
	bool LightPassesFacingPrecheck(CausticsLight light, bool hasLight, float3 worldNormal)
	{
		if (!hasLight || light.weight <= 0.0)
			return false;
		if (light.flatR.z <= 0.05)
			return false;
		return dot(worldNormal, -light.flatR) > -0.5;
	}

	float3 ComputeCausticsAboveWater(
		float3 worldPosition,
		float3 worldNormal,
		out bool outNeedsBvh,
		out float3 outWaterAbs,
		out float3 outReceiverAbs,
		out float3 outSunColor,
		out float3 outMasserColor,
		out float3 outSecundaColor)
	{
		// Caller gates worldNormal.z <= 0.35: reflected light travels upward, so up-facing receivers
		// cannot receive it. BVH outputs are filled only when an occluder traversal is needed.
		outNeedsBvh = false;
		outWaterAbs = 0.0.xxx;
		outReceiverAbs = 0.0.xxx;
		outSunColor = 0.0.xxx;
		outMasserColor = 0.0.xxx;
		outSecundaColor = 0.0.xxx;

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
		masserLight.blurMultiplier = 1.6;
		secundaLight.blurMultiplier = 1.8;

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
		bool primaryIsSun = false;
		if (hasSun && sunLight.direction.z < -0.05 && (!hasPrimary || sunScore > bestScore)) {
			primaryLight = sunLight;
			bestScore = sunScore;
			hasPrimary = true;
			primaryIsSun = true;
		}
		if (hasMasser && masserLight.direction.z < -0.05 && (!hasPrimary || masserScore > bestScore)) {
			primaryLight = masserLight;
			bestScore = masserScore;
			hasPrimary = true;
			primaryIsSun = false;
		}
		if (hasSecunda && secundaLight.direction.z < -0.05 && (!hasPrimary || secundaScore > bestScore)) {
			primaryLight = secundaLight;
			bestScore = secundaScore;
			hasPrimary = true;
			primaryIsSun = false;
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

		float3 primaryReflected = primaryLight.flatR;

		if (!LightPassesFacingPrecheck(sunLight, hasSun, worldNormal) &&
			!LightPassesFacingPrecheck(masserLight, hasMasser, worldNormal) &&
			!LightPassesFacingPrecheck(secundaLight, hasSecunda, worldNormal))
			return 0.0.xxx;

		// Receiver-cell water height; the sentinel means the cell has no water data.
		const float4 receiverWaterData = SharedData::GetWaterData(worldPosition);

		WaterSource src;
		if (!ResolveWaterSource(worldPosition, primaryReflected, receiverWaterData.w, fallbackFlowDir, fallbackFlowSpeed, src))
			return 0.0.xxx;

		// Only the water point must be water, not the receiver ground.
		float heightAbove = worldPosition.z - src.waterZ;

		if (heightAbove < MIN_RECEIVER_HEIGHT || heightAbove > reachUnits)
			return 0.0.xxx;

		const float primaryRayLength = heightAbove / primaryReflected.z;
		const float2 primaryWpos = worldPosition.xy - primaryReflected.xy * primaryRayLength;
		const float2 primaryAbsXY = primaryWpos + FrameBuffer::CameraPosAdjust.xy;
		float2 waterUV = primaryAbsXY * 0.005;

		// Factual water plane motion from the water form's normal-layer scroll, converted to caustic UV/world.
		const float2 waterVelocity = GetWaterVelocity(primaryAbsXY);
		const float2 panOffset = waterVelocity * (SharedData::Timer * CAUSTICS_UV_SCALE);

		// Pattern first: a zero pattern contributes nothing regardless of flow, normal, acceptance,
		// shadow, or occlusion, so skip all of those loads and tests.
		const float3 patternColor = SampleCausticsPattern(
			waterUV,
			primaryRayLength,
			panOffset,
			primaryLight.blurMultiplier,
			CausticsScreenMip(worldPosition, worldNormal, 1.0, -primaryReflected.xy / max(primaryReflected.z, 0.05)));
		if (patternColor.x <= 0.0)
			return 0.0.xxx;

		// The sun shadow map applies only to the sun term, sampled at the sun's projected water
		// point. Moon-only caustics must not inherit the sun shadow factor.
		float sunShadow = 1.0;
		if (hasSun) {
			float3 sunShadowPos;
			if (primaryIsSun) {
				sunShadowPos = primaryReflected.z > 0.05 ? float3((worldPosition - primaryReflected * primaryRayLength).xy, src.waterZ) : float3(primaryWpos, src.waterZ);
			} else if (sunLight.flatR.z > 0.05) {
				const float3 sunPos = worldPosition - sunLight.flatR * (heightAbove / sunLight.flatR.z);
				sunShadowPos = float3(sunPos.xy, src.waterZ);
			} else {
				sunShadowPos = float3(primaryWpos, src.waterZ);
			}
			sunShadow = ShoreDirectionalShadow(sunShadowPos);
			if (sunShadow <= 0.0 && !hasMasser && !hasSecunda)
				return 0.0.xxx;
		}

		// Local flow direction and speed drive the water normal and the pattern drift.
		const FlowSample flow = SampleWaterFlow(src.flowPointAbs, fallbackFlowDir, fallbackFlowSpeed);
		src.flowDir = flow.dir;
		src.flowSpeed = flow.speed;
		src.flowIsExact = flow.exact;

		float3 waterNormal = ComputeWaterNormalAtAbsolute(primaryAbsXY, src.flowDir, src.flowSpeed, src.flowIsExact, waterUV);

		// Secondary lights keep their own colour, weight, fade, and acceptance. Cache each
		// acceptance so the term does not reflect and test the ray a second time.
		float sunAccept = 0.0, sunFade = 0.0;
		float masserAccept = 0.0, masserFade = 0.0;
		float secundaAccept = 0.0, secundaFade = 0.0;
		if (hasSun && sunLight.weight > 0.0)
			sunAccept = CausticsAcceptance(reflect(sunLight.direction, waterNormal), worldNormal, heightAbove, reachUnits, sunFade);
		if (hasMasser && masserLight.weight > 0.0)
			masserAccept = CausticsAcceptance(reflect(masserLight.direction, waterNormal), worldNormal, heightAbove, reachUnits, masserFade);
		if (hasSecunda && secundaLight.weight > 0.0)
			secundaAccept = CausticsAcceptance(reflect(secundaLight.direction, waterNormal), worldNormal, heightAbove, reachUnits, secundaFade);
		if (sunAccept <= 0.0 && masserAccept <= 0.0 && secundaAccept <= 0.0)
			return 0.0.xxx;

		const float3 sunColor = hasSun ? patternColor * sunLight.color * sunLight.weight * sunFade * sunAccept * sunShadow : 0.0.xxx;
		const float3 masserColor = hasMasser ? patternColor * masserLight.color * masserLight.weight * masserFade * masserAccept : 0.0.xxx;
		const float3 secundaColor = hasSecunda ? patternColor * secundaLight.color * secundaLight.weight * secundaFade * secundaAccept : 0.0.xxx;
		const float3 total = sunColor + masserColor + secundaColor;

		if (!any(total > 0.0))
			return 0.0.xxx;

		outSunColor = sunColor * SHORE_STRENGTH;
		outMasserColor = masserColor * SHORE_STRENGTH;
		outSecundaColor = secundaColor * SHORE_STRENGTH;
		const float3 result = total * SHORE_STRENGTH;
		if (ShoreBvhParams.x > 0.5) {
			outNeedsBvh = true;
			outWaterAbs = float3(primaryAbsXY, src.waterZ + FrameBuffer::CameraPosAdjust.z);
			outReceiverAbs = worldPosition + FrameBuffer::CameraPosAdjust.xyz;
		}
		return result;
	}

	float3 ComputeCausticsAboveWaterTraced(float3 worldPosition, float3 worldNormal)
	{
		bool needsBvh;
		float3 waterAbs;
		float3 receiverAbs;
		float3 sunColor, masserColor, secundaColor;
		const float3 result = ComputeCausticsAboveWater(
			worldPosition, worldNormal, needsBvh, waterAbs, receiverAbs, sunColor, masserColor, secundaColor);
		if (!any(result > 0.0) || !needsBvh)
			return result;

		float3 total = 0.0.xxx;
		// One syntactic traversal call site covers the three incoming legs and the shared receiver leg.
		[loop] for (uint leg = 0; leg < 4; ++leg)
		{
			float3 contribution = 0.0.xxx;
			if (leg == 0)
				contribution = sunColor;
			else if (leg == 1)
				contribution = masserColor;
			else if (leg == 2)
				contribution = secundaColor;
			const bool receiverLeg = leg == 3;
			if (receiverLeg) {
				if (!any(total > 0.0))
					continue;
			} else if (!any(contribution > 0.0)) {
				continue;
			}

			float3 to;
			float endPad;
			float3 endNormal;
			if (receiverLeg) {
				to = receiverAbs;
				endPad = SHORE_BVH_RECEIVER_PAD;
				endNormal = worldNormal;
			} else {
				float3 toLight;
				if (leg == 0)
					toLight = normalize(SharedData::DirLightDirection.xyz);
				else if (leg == 1)
					toLight = normalize(SharedData::MasserDirection.xyz);
				else
					toLight = normalize(SharedData::SecundaDirection.xyz);
				to = waterAbs + toLight * SHORE_BVH_SUN_LENGTH;
				endPad = 0.0;
				endNormal = 0.0.xxx;
			}

			if (ShoreBvhSegmentBlocked(waterAbs, to, SHORE_BVH_EPSILON, endPad, endNormal)) {
				if (receiverLeg)
					return 0.0.xxx;
			} else if (!receiverLeg) {
				total += contribution;
			}
		}
		return total;
	}

	// World-space only. Pattern samples first; the traced wrapper applies occluder BVH tests.
	// Caller gates worldNormal.z <= 0.35: reflected light travels upward.
	float3 ComputePointLightCaustics(
		float3 worldPosition,
		float3 worldNormal,
		out bool outNeedsBvh,
		out float3 outLightAbs,
		out float3 outWaterAbs,
		out float3 outReceiverAbs)
	{
		outNeedsBvh = false;
		outLightAbs = 0.0.xxx;
		outWaterAbs = 0.0.xxx;
		outReceiverAbs = 0.0.xxx;

		const int lightCount = (int)ShorePointCounts.x;
		if (lightCount <= 0 || ShorePointCounts.z <= 0.0)
			return 0.0.xxx;

		const float3 P = worldPosition + FrameBuffer::CameraPosAdjust.xyz;
		const float2 fallbackFlowDir = SHORE_FALLBACK_FLOW_DIR;
		const float fallbackFlowSpeed = 1.0;

		// Phase 1 picks the strongest light-surface pair using only cheap arithmetic.
		// The heightfield veto is checked once for the top candidate; only when it fails
		// does a second pass run the original per-record check.
		bool hasBest = false;
		float bestScore = 0.0;
		float3 bestL = 0.0.xxx;
		float3 bestW = 0.0.xxx;
		float3 bestToWater = 0.0.xxx;
		float3 bestLightDir = 0.0.xxx;
		float bestRayLength = 0.0;
		float3 bestLightColor = 0.0.xxx;
		float bestSurfaceZ = 0.0;
		float bestReceiverAbove = 0.0;
		float bestReach2 = 0.0;
		float bestProjectionScale = 1.0;
		float2 bestVelocity = float2(0.0, 0.0);

		[loop] for (int phase = 0; phase < 2; ++phase)
		{
			hasBest = false;
			bestScore = 0.0;
			const bool checkTile = phase == 1;

			[loop] for (int i = 0; i < lightCount; ++i)
			{
				const float4 lightSlot = ShorePointLight[i];
				const float reach = lightSlot.w;
				if (reach <= 0.0)
					continue;
				const float3 L = lightSlot.xyz;
				const float3 fromLight = P - L;
				const float reachSq = reach * reach;
				if (dot(fromLight, fromLight) > reachSq)
					continue;

				const int pairCount = (int)ShorePointPairCounts[i];
				if (pairCount <= 0)
					continue;

				const float4 colorSlot = ShorePointLightColor[i];
				const float3 lightBase = colorSlot.xyz;
				const float lumaBase = colorSlot.w;
				// Every pair's score is at most lumaBase. The strict score comparison keeps the
				// earlier candidate on a tie, so a light that cannot beat the current best is skipped.
				if (hasBest && lumaBase <= bestScore)
					continue;
				const float reach2 = reach * 2.0;
				const float invReach = rcp(reach);
				const float invReach2 = invReach * invReach;
				const float invReach2Upper = 0.5 * invReach;
				const int pairBase = i * 8;

				[loop] for (int j = 0; j < pairCount; ++j)
				{
					const ShorePointLightSurfacePair pair = ShorePointPairs[pairBase + j];
					const float4 surfaceSlot = pair.Surface;
					const float4 params = pair.Params;
					const float surfaceZ = params.x;
					const float lightAbove = params.y;
					const float receiverAbove = P.z - surfaceZ;
					if (receiverAbove < MIN_RECEIVER_HEIGHT || receiverAbove >= reach2)
						continue;

					// Mirror light is at (L.xy, 2 * surfaceZ - L.z); intersecting its ray to P
					// with the plane gives W.xy = lerp(L.xy, P.xy, lightAbove / (receiverAbove + lightAbove)).
					const float denom = receiverAbove + lightAbove;
					const float2 q = (L.xy - surfaceSlot.xy) * denom + fromLight.xy * lightAbove;
					if (!SurfaceContainsScaled(surfaceSlot, params.z, pair.Rotation, q, denom))
						continue;
					const float invDenom = rcp(denom);
					const float2 wXY = surfaceSlot.xy + q * invDenom;
					const float t = lightAbove * invDenom;
					const float3 W = float3(wXY, surfaceZ);
					const float3 toWater = float3(wXY - L.xy, -lightAbove);

					const float legLen2 = dot(toWater, toWater);
					if (legLen2 <= 1e-8 || legLen2 > reachSq)
						continue;
					const float invLeg = rsqrt(legLen2);
					const float reachFade = saturate(1.0 - legLen2 * invReach2);
					const float lightLuma = lumaBase * reachFade;
					if (lightLuma < 0.01)
						continue;

					// Candidate ordering uses a conservative flat-water score: the exact tilted normal
					// and acceptance run once for the winning pair below. A tilt can rotate the reflected
					// ray by at most ~46 degrees, so facing < -0.72 can never pass the exact test.
					const float3 lightDir = toWater * invLeg;
					const float3 flatR = float3(lightDir.x, lightDir.y, -lightDir.z);
					const float flatFacing = dot(worldNormal, -flatR);
					if (flatFacing < -0.72)
						continue;
					const float proxyAcceptance = saturate(flatFacing + 0.75);
					// 1 / max(flatR.z, 0.05) without a divide; params.w = 1 / lightAbove.
					const float flatRz = -lightDir.z;
					float proxyRayLength;
					if (flatRz > 0.05)
						proxyRayLength = receiverAbove * legLen2 * invLeg * params.w;
					else
						proxyRayLength = receiverAbove * 20.0;
					const float proxyReachT = saturate(proxyRayLength * invReach2Upper);
					const float proxyOneMinus = 1.0 - proxyReachT;
					float proxyFade = proxyOneMinus * proxyOneMinus *
					                  smoothstep(0.0, 1.0, saturate(proxyOneMinus / SHORE_EDGE_SOFTNESS));
					proxyFade = max(proxyFade, 1e-3);
					const float score = lightLuma * proxyAcceptance * proxyFade;
					if (hasBest && score <= bestScore)
						continue;

					// Heightfield first: a built tile is authoritative. Every surface below must pass
					// the water-presence check, including small or synthetic bounds that overhang land.
					if (checkTile && BuiltTileRejectsPoint(W.xy, surfaceZ))
						continue;

					hasBest = true;
					bestScore = score;
					bestL = L;
					bestW = W;
					bestToWater = toWater;
					bestLightDir = lightDir;
					bestRayLength = proxyRayLength;
					bestLightColor = lightBase * reachFade;
					bestSurfaceZ = surfaceZ;
					bestReceiverAbove = receiverAbove;
					bestReach2 = reach2;
					bestProjectionScale = t;
					bestVelocity = pair.Velocity.xy;
				}
			}

			if (!hasBest)
				break;
			if (checkTile)
				break;
			if (!BuiltTileRejectsPoint(bestW.xy, bestSurfaceZ))
				break;
			// The top candidate is dry in the built tile: rerun original per-record selection.
		}

		if (!hasBest)
			return 0.0.xxx;

		const float2 relativeBestXY = bestW.xy - FrameBuffer::CameraPosAdjust.xy;
		const float2 bestWaterUV = (relativeBestXY + FrameBuffer::CameraPosAdjust.xy) * 0.005;
		// Prefer per-texel exterior velocity; fall back to the surface velocity in interiors or
		// before the mask tile exists.
		float2 waterVelocity = bestVelocity;
		if (ShoreCausticsFrame.y > 0.5) {
			int2 velocitySlot, velocityTexel;
			GetWaterMaskTexel(bestW.xy, velocitySlot, velocityTexel);
			if (ShoreWaterHeight.Load(int3(velocitySlot, 0)).y > 0.5) {
				const float2 texVelocity = ShoreWaterVelocity.Load(int3(velocityTexel, 0));
				if (dot(texVelocity, texVelocity) > 0.0)
					waterVelocity = texVelocity;
			}
		}
		const float2 panOffset = waterVelocity * (SharedData::Timer * CAUSTICS_UV_SCALE);
		const float mirrorZ = 2.0 * bestSurfaceZ - bestL.z;
		const float2 traceShear = -bestToWater.xy / max(P.z - mirrorZ, 1.0);

		const float3 patternColor = SampleCausticsPattern(
			bestWaterUV, bestRayLength, panOffset, 1.0,
			CausticsScreenMip(worldPosition, worldNormal, bestProjectionScale, traceShear));
		// Neutral caustic texels give zero pattern regardless of flow, normal, acceptance, or occlusion.
		if (patternColor.x <= 0.0)
			return 0.0.xxx;

		float2 normalWaterUV;
		const float3 waterNormal = ComputeWaterNormalAt(
			relativeBestXY, fallbackFlowDir, fallbackFlowSpeed, true, normalWaterUV);
		float bestFade;
		const float bestAcceptance = CausticsAcceptance(
			reflect(bestLightDir, waterNormal), worldNormal, bestReceiverAbove, bestReach2, bestFade);
		if (bestAcceptance <= 0.0)
			return 0.0.xxx;

		const float3 result = patternColor * bestLightColor * (bestAcceptance * bestFade) * SHORE_STRENGTH;
		if (ShoreBvhParams.x > 0.5) {
			outNeedsBvh = true;
			outLightAbs = bestL;
			outWaterAbs = bestW;
			outReceiverAbs = P;
		}
		return result;
	}

	// Tests both occluder legs only when the pattern contributes and the BVH is bound.
	float3 ComputePointLightCausticsTraced(float3 worldPosition, float3 worldNormal)
	{
		bool needsBvh;
		float3 lightAbs;
		float3 waterAbs;
		float3 receiverAbs;
		const float3 result = ComputePointLightCaustics(worldPosition, worldNormal, needsBvh, lightAbs, waterAbs, receiverAbs);
		if (!any(result > 0.0) || !needsBvh)
			return result;

		// One syntactic call site keeps the two point-light legs from duplicating the traversal in fxc.
		[loop] for (uint leg = 0; leg < 2; ++leg)
		{
			const float3 from = leg == 0 ? lightAbs : waterAbs;
			const float3 to = leg == 0 ? waterAbs : receiverAbs;
			const float startPad = leg == 0 ? SHORE_BVH_LIGHT_PAD : SHORE_BVH_EPSILON;
			const float endPad = leg == 0 ? SHORE_BVH_EPSILON : SHORE_BVH_RECEIVER_PAD;
			const float3 endNormal = leg == 0 ? float3(0.0, 0.0, 0.0) : worldNormal;
			if (ShoreBvhSegmentBlocked(from, to, startPad, endPad, endNormal))
				return 0.0.xxx;
		}
		return result;
	}
}
