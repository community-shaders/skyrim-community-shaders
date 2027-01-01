// Culls tree LOD instances for the main camera in the depth segment's two phases.
// Phase 1 runs a thread per instance record (shape slot id / 75, record id % 75) against the frustum and last frame's HZB. Phase 2 tests what
// that hid against the rebuilt HZB and appends after phase 1's. The colour pass draws both phases'. The depth commit zeroes the counts.
#include "Common/LinearDispatch.hlsli"
#include "ORGModuleServices/HzbTest.hlsli"
#include "SceneRenderer/BuildDrawsLatch.hlsli"

// Must match TreeLodCullConstants in TreeLodTables.h.
cbuffer TreeLodCullConstants : register(b0)
{
	uint ShapesIndex;     // ByteAddressBuffer: TreeInstances::ShapeRow per shape slot
	uint InstancesIndex;  // ByteAddressBuffer: TreeInstances::Instance, kMaxGroupInstances per shape slot
	uint VisibleIndex;    // RWByteAddressBuffer, the header, the visible indices, the retest indices
	uint LatchIndex;      // ByteAddressBuffer, the depth segment's BuildDrawsLatch
	uint LatchOffset;
	uint DrawIndex;      // ByteAddressBuffer, TreeInstances::DrawRow: its shapeSlots bounds the slots (0 when not drawing), and its wind
	uint Phase;          // 1 or 2
	uint RetestOffset;   // bytes to the retest list's first index
	uint HzbIndex;       // Texture2D<float>, 0 when there is no HZB
	uint HzbSizePacked;  // mip 0: width in the low 16 bits, height in the high 16
	uint HzbMips;
	uint Padding0;
}

static const uint kMaxGroupInstances = 75;  // Mirrors kMaxGroupInstances
static const uint kShapeRowBytes = 32;      // Mirrors sizeof(TreeInstances::ShapeRow)
static const uint kInstanceBytes = 32;      // Mirrors sizeof(TreeInstances::Instance)
// TreeInstances::DrawRow's shapeSlots, and its copy of TreeWindCB (TreeWind.hlsli), all zero without Tree Wind.
static const uint kDrawShapeSlots = 44;  // Mirrors offsetof(TreeInstances::DrawRow, shapeSlots)
static const uint kDrawWind = 64;        // Mirrors offsetof(TreeInstances::DrawRow, wind)
// TreeInstances::VisibleHeader. The three draws' DrawInstanced arguments, the retest count, then the visible indices.
static const uint kPhaseOneInstances = 4;    // Mirrors offsetof(TreeInstances::VisibleHeader, phaseOne) + 4
static const uint kPhaseTwoInstances = 20;   // Mirrors offsetof(TreeInstances::VisibleHeader, phaseTwo) + 4
static const uint kColourInstances = 36;     // Mirrors offsetof(TreeInstances::VisibleHeader, colour) + 4
static const uint kRetestCount = 48;         // Mirrors offsetof(TreeInstances::VisibleHeader, retests)
static const uint kVisibleHeaderBytes = 64;  // Mirrors sizeof(TreeInstances::VisibleHeader)

// Tests the HZB only in cull mode 2 with an HZB bound.
bool Occluded(BuildDrawsLatch a_latch, float3 a_centre, float a_radius)
{
	if ((a_latch.cullFlags & 0xFu) < 2)
		return false;
	HzbView view;
	view.ViewProj = RowsMatrix(a_latch.viewProj);
	view.Eye = a_latch.cullEye.xyz;
	view.Index = HzbIndex;
	view.BaseSize = HzbUnpackSize(HzbSizePacked);
	view.Mips = HzbMips;
	view.UvScale = HzbUnpackUvScale(a_latch.hzbUvScalePacked);
	return HzbTest(view, a_centre, a_radius).Occluded;
}

// The farthest this frame's wind can move the top of a billboard of at most a_height. TreeWind::GetBillboardOffset with every sine,
// random and distance at its worst, so the two must match. The engine's bound leaves the sway out.
float SwayReach(float a_height)
{
	ByteAddressBuffer draw = ResourceDescriptorHeap[DrawIndex];
	const float windSpeed = asfloat(draw.Load(kDrawWind + 8));
	const float3 params = asfloat(draw.Load3(kDrawWind + 16));  // amplitude, near distance, enabled
	if (params.z <= 0.5)
		return 0.0;
	const float nearScale = asfloat(draw.Load(kDrawWind + 56));
	const float gustStrength = asfloat(draw.Load(kDrawWind + 64));
	// Sway: 0.5 + 0.5 * 1.35 along the wind and 0.3 across it.
	const float sway = length(float2(1.175, 0.3)) * abs(params.x) * (0.35 + 0.65 * saturate(windSpeed));
	const float scale = clamp(a_height / 1600.0, 0.25, 1.25) * 1.2 * 4.0;
	return sway * scale * max(nearScale, 1.0) * (1.0 + max(gustStrength, 0.0));
}

// The engine's group AABB pads each instance by its type's larger extent times scale, which holds the billboard any way it turns. The wind's
// reach is added. HzbTest projects the sphere's cube, which is that box. The frustum's sphere holds it at sqrt(3) times the radius.
// False for a record past the slot's count, or hidden with scale 0.
bool Bound(uint a_index, out float3 a_centre, out float a_radius)
{
	const uint slot = a_index / kMaxGroupInstances;
	const uint record = a_index % kMaxGroupInstances;
	ByteAddressBuffer shapes = ResourceDescriptorHeap[ShapesIndex];
	const uint shapeBase = slot * kShapeRowBytes;
	a_centre = float3(0, 0, 0);
	a_radius = 0;
	if (record >= shapes.Load(shapeBase + 16))
		return false;
	const float3 translate = asfloat(shapes.Load3(shapeBase));
	const float extent = asfloat(shapes.Load(shapeBase + 20));
	ByteAddressBuffer instances = ResourceDescriptorHeap[InstancesIndex];
	const uint2 words = instances.Load2(a_index * kInstanceBytes);  // x, y | z, scale
	const float scale = f16tof32(words.y >> 16);
	if (scale <= 0.0f)
		return false;
	a_centre = translate + float3(f16tof32(words.x), f16tof32(words.x >> 16), f16tof32(words.y));
	a_radius = extent * scale;
	a_radius += SwayReach(a_radius);
	return true;
}

[numthreads(64, 1, 1)] void main(uint3 a_thread : SV_DispatchThreadID) {
	const uint id = LinearThread(a_thread.xy, 64);
	RWByteAddressBuffer visible = ResourceDescriptorHeap[VisibleIndex];
	uint index;
	if (Phase == 2) {
		if (id >= visible.Load(kRetestCount))
			return;
		index = visible.Load(RetestOffset + id * 4);
	} else {
		ByteAddressBuffer draw = ResourceDescriptorHeap[DrawIndex];
		if (id / kMaxGroupInstances >= draw.Load(kDrawShapeSlots))
			return;
		index = id;
	}
	float3 centre;
	float radius;
	if (!Bound(index, centre, radius))
		return;
	const BuildDrawsLatch latch = BuildDrawsLatchAt(LatchIndex, LatchOffset);
	// Phase 2 already has its frustum answer from phase 1 and only revisits occlusion.
	if (Phase != 2 && !LatchInView(latch, centre, radius * 1.7320508))
		return;
	uint at;
	if (Occluded(latch, centre, radius)) {
		if (Phase != 2) {
			visible.InterlockedAdd(kRetestCount, 1u, at);
			visible.Store(RetestOffset + at * 4, index);
		}
		return;
	}
	uint scratch;
	visible.InterlockedAdd(kColourInstances, 1u, scratch);
	if (Phase == 2) {
		// After phase 1's. DistantTree.hlsl reads phase 1's count, where phase 2's draw starts.
		visible.InterlockedAdd(kPhaseTwoInstances, 1u, at);
		at += visible.Load(kPhaseOneInstances);
	} else {
		visible.InterlockedAdd(kPhaseOneInstances, 1u, at);
	}
	visible.Store(kVisibleHeaderBytes + at * 4, index);
}
