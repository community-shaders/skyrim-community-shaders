// FlickerScope: the crop requests of this run. One thread per tile pixel, one z layer per request and role: the request's rect
// of that role's crop ring slice, sampled bilinearly into a FS_TILE_W x FS_TILE_H tile of packed RGBA8 in the crop buffer.

#include "Common/OrgResources.hlsli"
#include "FlickerScope/Common.hlsli"

#define CROP_RESOURCES(X)                               \
	X(SRV, Texture2DArray<float4>, CropRing, 0)          \
	X(UAV, RWStructuredBuffer<uint>, CropBuffer, 0)      \
	X(SAMPLER, SamplerState, LinearSampler, 0)           \
	X(LATCH, FrameConstants, Frame, 0)                   \
	X(LATCH, CropConstants, Crops, 1)
ORG_PUSH_BLOCK(CROP_RESOURCES(ORG_HANDLE))
CROP_RESOURCES(ORG_RESOURCE)

uint Pack(float3 a_rgb)
{
	const uint3 c = (uint3)round(saturate(a_rgb) * 255.0);
	return c.r | (c.g << 8) | (c.b << 16) | (255u << 24);
}

[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID)
{
	const uint request = tid.z / FS_CROP_ROLES;
	const uint role = tid.z % FS_CROP_ROLES;
	if (request >= Frame.Crop.y || tid.x >= FS_TILE_W || tid.y >= FS_TILE_H)
		return;
	const uint4 high = Crops.Slots[request * 2 + 1];
	if (role >= high.w)
		return;
	const uint4 low = Crops.Slots[request * 2];
	const uint slot = role < 4 ? low[role] : high[role - 4];
	const float4 rect = Crops.Rect[request];
	const float2 uv = lerp(rect.xy, rect.zw, (float2(tid.xy) + 0.5) / float2(FS_TILE_W, FS_TILE_H));
	const float3 rgb = CropRing.SampleLevel(LinearSampler, float3(uv, slot), 0).rgb;
	if (tid.x == 0 && tid.y == 0 && role == 0)
		CropBuffer[request] = request + 1;
	CropBuffer[FS_CROP_HEADER + (request * FS_CROP_ROLES + role) * FS_TILE_W * FS_TILE_H + tid.y * FS_TILE_W + tid.x] = Pack(rgb);
}
