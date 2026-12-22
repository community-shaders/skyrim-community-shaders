// Reduces the frame's opaque depth for BlockCulling.cpp: each texel is the farthest depth of its part of the screen
// (0 near, 1 far), or 1, which hides nothing, where anything nearer than NearestOccluder is in it.
Texture2D<float> SceneDepth : register(t0);
RWTexture2D<float> Occluders : register(u0);

cbuffer OccluderParams : register(b0)
{
	uint2 SourceSize;
	uint2 OutputSize;
	float NearestOccluder;
	float3 Pad;
};

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= OutputSize))
		return;

	const uint2 first = id.xy * SourceSize / OutputSize;
	const uint2 last = min(((id.xy + 1) * SourceSize + OutputSize - 1) / OutputSize, SourceSize);
	float farthest = 0;
	for (uint y = first.y; y < last.y; ++y) {
		for (uint x = first.x; x < last.x; ++x) {
			const float depth = SceneDepth[uint2(x, y)];
			farthest = max(farthest, depth < NearestOccluder ? 1.0 : depth);
		}
	}
	Occluders[id.xy] = farthest;
}
