// FlickerScope: the return-to-baseline test, one group per 8x8-pixel cell.
//
// Every role of the ring is aligned to role 1 (b, the frame before the hold): through the motion vectors (mode mv, chained
// backward to role 0 and inverted forward by fixed-point iteration), through depth and the cameras (mode camera), or not at
// all (mode none). Per pixel and hold h (frames s..s+h-1, a = s+h):
//
//   spike(h) = min over the hold of min(D(x_i, x_b), D(x_i, x_a)) - D(x_b, x_a) - max(D(x_b, x_b-1), D(x_a+1, x_a))
//
// Monotonic change (a pan, a fade) leaves D(x_b, x_a) at least as large as the hold's distances, so only change that leaves and
// comes back scores. A baseline pixel whose reprojected depth disagrees with role 1's is unknown (disoccluded), never changed;
// the held frames are not depth-tested, since a flicker may change depth. A cell's score is its best quadrant's mean positive
// spike. It flags when the score passes max(absolute floor, ratio x its noise floor) and the cell does not blink often; the
// noise floor and blink rate are EMAs kept per cell (CellState). Flagged cells are appended to the readback list.
//
// A cell is marked near when some of its pixels hold, in the first held frame, a surface within FS_NEAR_UNITS of the eye where
// role 1 had one at least twice as far: geometry passing close to the camera (a branch in a flight), which moves across the screen
// faster than the motion vectors follow. The mark is a label for the event; it does not gate the test.

#include "Common/OrgResources.hlsli"
#include "FlickerScope/Common.hlsli"

#define DETECT_RESOURCES(X)                           \
	X(SRV, Texture2DArray<float4>, ColorRing, 0)      \
	X(SRV, Texture2DArray<float>, DepthRing, 1)       \
	X(SRV, Texture2DArray<float2>, MotionRing, 2)     \
	X(UAV, RWTexture2D<float2>, CellState, 0)         \
	X(UAV, RWStructuredBuffer<uint>, ListBuffer, 1)   \
	X(SAMPLER, SamplerState, LinearSampler, 0)        \
	X(LATCH, FrameConstants, Frame, 0)                \
	X(LATCH, CameraConstants, Cameras, 1)
ORG_PUSH_BLOCK(DETECT_RESOURCES(ORG_HANDLE))
DETECT_RESOURCES(ORG_RESOURCE)

#define FS_FIXED 1024.0
#define FS_NEAR_UNITS 600.0
#define FS_NEAR_PIXELS 4
// Run.y bits: test (update the cell state) and flag (append flagged cells; off while the floors warm up).
#define FS_RUN_TEST 1
#define FS_RUN_FLAG 2

float4 CameraRow(uint a_row)
{
#if defined(ORG_BINDLESS)
	// One row at a time: loading the whole struct would put every role's matrices in each thread's registers.
	return OrgLatch_Cameras.Load<float4>(OrgOffset_Cameras + a_row * 16);
#else
	return Cameras.Rows[a_row];
#endif
}

float4 Apply(uint a_base, float4 a_p)
{
	return float4(dot(CameraRow(a_base), a_p), dot(CameraRow(a_base + 1), a_p), dot(CameraRow(a_base + 2), a_p), dot(CameraRow(a_base + 3), a_p));
}

float2 NdcOf(float2 a_uv)
{
	return float2(a_uv.x * 2.0 - 1.0, 1.0 - a_uv.y * 2.0);
}

bool OnScreen(float2 a_uv)
{
	return all(a_uv >= 0.0) && all(a_uv <= 1.0);
}

/** @brief Role a_role's NDC position (a_uv, its depth) as a position relative to role 1's eye; w = 0 for a point at infinity. */
float4 BackProject(uint a_role, float2 a_uv, float a_depth)
{
	const float4 p = Apply(a_role * 8 + 4, float4(NdcOf(a_uv), a_depth, 1.0));
	return abs(p.w) > 1e-7 ? float4(p.xyz / p.w, 1.0) : float4(0, 0, 0, 0);
}

float2 MotionAt(uint a_role, float2 a_uv)
{
	return MotionRing.SampleLevel(LinearSampler, float3(a_uv, RoleSlot(Frame, a_role)), 0);
}

float3 ColorAt(uint a_role, float2 a_uv)
{
	return ColorRing.SampleLevel(LinearSampler, float3(a_uv, RoleSlot(Frame, a_role)), 0).xyz - float3(0.0, 0.5, 0.5);
}

groupshared uint gsScore[FS_MAX_HOLD][4];
groupshared uint gsValid[FS_MAX_HOLD][4];
groupshared uint gsNoise[4];
groupshared uint gsNoiseCount[4];
groupshared uint gsCamera[4];
groupshared uint gsCameraCount[4];
groupshared int gsLumaDelta;
groupshared uint gsDelta;
groupshared uint gsNear;

[numthreads(FS_CELL, FS_CELL, 1)] void main(uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID, uint gindex : SV_GroupIndex)
{
	const uint maxHold = min(Frame.Ring.z, FS_MAX_HOLD);
	const uint roles = maxHold + 4;
	if (gindex < FS_MAX_HOLD * 4) {
		gsScore[gindex / 4][gindex % 4] = 0;
		gsValid[gindex / 4][gindex % 4] = 0;
	}
	if (gindex < 4) {
		gsNoise[gindex] = 0;
		gsNoiseCount[gindex] = 0;
		gsCamera[gindex] = 0;
		gsCameraCount[gindex] = 0;
	}
	if (gindex == 0) {
		gsLumaDelta = 0;
		gsDelta = 0;
		gsNear = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 pixel = gid * FS_CELL + gtid;
	const uint quadrant = (gtid.x >= FS_CELL / 2 ? 1 : 0) + (gtid.y >= FS_CELL / 2 ? 2 : 0);
	const uint mode = Frame.Ring.w;
	if (all(pixel < Frame.Size.xy)) {
		const float2 size = float2(Frame.Size.xy);
		const float2 uvB = (float2(pixel) + 0.5) * Frame.Scale.xy;
		const float depthB = DepthRing.Load(int4(pixel, RoleSlot(Frame, 1), 0));
		const float4 pointB = BackProject(1, uvB, depthB);
		const float distanceB = length(pointB.xyz);
		const float3 ndcB = float3(NdcOf(uvB), depthB);

		float2 uv[FS_MAX_ROLES] = (float2[FS_MAX_ROLES])0;
		float3 x[FS_MAX_ROLES];
		bool on[FS_MAX_ROLES];
		bool consistent[FS_MAX_ROLES];
		float heldDistance = 1e9;
		uv[1] = uvB;
		[unroll] for (uint r = 0; r < FS_MAX_ROLES; ++r) {
			if (r >= roles || r == 1)
				continue;
			float2 at = uvB;
			if (mode == FS_MODE_CAMERA) {
				const float4 clip = Apply(r * 8, float4(ndcB, 1.0));
				at = clip.w > 1e-7 ? float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) : float2(-1, -1);
			} else if (mode == FS_MODE_MV) {
				if (r == 0)
					at = uvB + MotionAt(1, uvB);
				else {
					// Role r's motion maps it to role r - 1: find q with q + motion(q) = uv[r - 1].
					const float2 target = uv[r - 1];
					float2 q = target - MotionAt(r, target);
					[unroll] for (uint i = 0; i < 2; ++i)
						q = target - MotionAt(r, q);
					at = q;
				}
			}
			uv[r] = at;
		}
		[unroll] for (uint r2 = 0; r2 < FS_MAX_ROLES; ++r2) {
			if (r2 >= roles)
				continue;
			on[r2] = OnScreen(uv[r2]);
			x[r2] = on[r2] ? ColorAt(r2, uv[r2]) : 0;
			consistent[r2] = on[r2];
			if (r2 != 1 && on[r2] && mode != FS_MODE_NONE) {
				const int2 at = int2(min(uv[r2] * size, size - 1.0));
				const float4 pointR = BackProject(r2, uv[r2], DepthRing.Load(int4(at, RoleSlot(Frame, r2), 0)));
				const bool farB = pointB.w == 0.0, farR = pointR.w == 0.0;
				consistent[r2] = (farB && farR) || (!farB && !farR && length(pointR.xyz - pointB.xyz) <= Frame.Ema.z * distanceB + 4.0);
				if (r2 == 2 && !farR)
					heldDistance = length(pointR.xyz);
			}
		}

		[loop] for (uint h = 1; h <= maxHold; ++h) {
			const uint a = 2 + h;
			bool valid = consistent[0] && consistent[1] && consistent[a] && consistent[a + 1];
			float held = 1e9;
			for (uint i = 2; i < a; ++i) {
				valid = valid && on[i];
				held = min(held, min(Distance(x[i], x[1]), Distance(x[i], x[a])));
			}
			const float unsteady = max(Distance(x[1], x[0]), Distance(x[a + 1], x[a]));
			const float spike = held - Distance(x[1], x[a]) - unsteady;
			if (valid) {
				InterlockedAdd(gsValid[h - 1][quadrant], 1);
				if (spike > 0.0)
					InterlockedAdd(gsScore[h - 1][quadrant], (uint)(min(spike, 4.0) * FS_FIXED));
			}
		}
		if (consistent[0] && consistent[1]) {
			InterlockedAdd(gsNoise[quadrant], (uint)(min(Distance(x[1], x[0]), 4.0) * FS_FIXED));
			InterlockedAdd(gsNoiseCount[quadrant], 1);
		}
		if (mode == FS_MODE_MV && consistent[1]) {
			// The camera's alignment of role 0, as a check on the motion vectors.
			const float4 clip = Apply(0, float4(ndcB, 1.0));
			const float2 at = clip.w > 1e-7 ? float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) : float2(-1, -1);
			if (OnScreen(at)) {
				InterlockedAdd(gsCamera[quadrant], (uint)(min(Distance(x[1], ColorAt(0, at)), 4.0) * FS_FIXED));
				InterlockedAdd(gsCameraCount[quadrant], 1);
			}
		}
		if (heldDistance < FS_NEAR_UNITS && (pointB.w == 0.0 || distanceB > 2.0 * heldDistance))
			InterlockedAdd(gsNear, 1);
		if (consistent[1] && on[2]) {
			InterlockedAdd(gsLumaDelta, (int)round((x[2].x - x[1].x) * FS_FIXED));
			InterlockedAdd(gsDelta, (uint)(min(Distance(x[2], x[1]), 4.0) * FS_FIXED));
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (gindex != 0)
		return;

	const float minValid = Frame.Gate.w;
	const float quadrantPixels = FS_CELL * FS_CELL / 4;
	float score = 0.0, validFraction = 0.0;
	uint hold = 1;
	for (uint h = 1; h <= maxHold; ++h) {
		float best = 0.0;
		uint validPixels = 0;
		for (uint q = 0; q < 4; ++q) {
			validPixels += gsValid[h - 1][q];
			if ((float)gsValid[h - 1][q] >= minValid * quadrantPixels)
				best = max(best, gsScore[h - 1][q] / FS_FIXED / gsValid[h - 1][q]);
		}
		if (best > score) {
			score = best;
			hold = h;
			validFraction = validPixels / (4.0 * quadrantPixels);
		} else if (h == 1)
			validFraction = validPixels / (4.0 * quadrantPixels);
	}
	float noise = 0.0, camera = 0.0;
	bool measured = false;
	for (uint q2 = 0; q2 < 4; ++q2) {
		if ((float)gsNoiseCount[q2] >= minValid * quadrantPixels) {
			noise = max(noise, gsNoise[q2] / FS_FIXED / gsNoiseCount[q2]);
			measured = true;
		}
		if ((float)gsCameraCount[q2] >= minValid * quadrantPixels)
			camera = max(camera, gsCamera[q2] / FS_FIXED / gsCameraCount[q2]);
	}

	const float2 state = CellState[gid];
	const float threshold = max(Frame.Gate.x, Frame.Gate.y * state.x);
	const bool testable = validFraction >= minValid;
	const bool raw = testable && score > threshold;
	const bool flagged = raw && state.y < Frame.Gate.z;
	// A cell first measured takes its residual as its floor.
	const float nextNoise = !measured ? state.x : (state.x == 0.0 ? noise : lerp(state.x, noise, Frame.Ema.x));
	const float nextBlink = lerp(state.y, testable && score > 0.5 * threshold ? 1.0 : 0.0, Frame.Ema.y);
	CellState[gid] = float2(nextNoise, nextBlink);

	if (all(gid == 0))
		ListBuffer[FS_TESTED] = 1;
	if (testable)
		InterlockedAdd(ListBuffer[FS_VALID_CELLS], 1);
	if (!raw)
		return;
	InterlockedAdd(ListBuffer[FS_RAW_FLAGGED], 1);
	if (!flagged || (Frame.Run.y & FS_RUN_FLAG) == 0)
		return;
	uint index;
	InterlockedAdd(ListBuffer[FS_COUNT], 1, index);
	if (index >= Frame.Run.w)
		return;
	const float lumaShare = gsDelta > 0 ? saturate(abs((float)gsLumaDelta) / (float)gsDelta) : 0.0;
	const bool suspect = mode == FS_MODE_MV && noise > 2.0 * camera + 0.02;
	const uint base = FS_HEADER_WORDS + index * FS_ITEM_WORDS;
	ListBuffer[base + 0] = (gid.y << 16) | gid.x;
	ListBuffer[base + 1] = hold | ((uint)(saturate(validFraction) * 255.0) << 8) | ((uint)(lumaShare * 255.0) << 16) | ((suspect ? 1u : 0u) << 24) | ((gsNear >= FS_NEAR_PIXELS ? 1u : 0u) << 25);
	ListBuffer[base + 2] = asuint(score);
	ListBuffer[base + 3] = asuint(threshold);
	ListBuffer[base + 4] = asuint(state.x);
	ListBuffer[base + 5] = asuint(noise);
	ListBuffer[base + 6] = asuint(camera);
	ListBuffer[base + 7] = asuint(state.y);
}
