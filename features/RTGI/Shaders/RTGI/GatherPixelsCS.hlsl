#define GATHER_DIRECTIONS 2
#define PROBE_USE u1
#define PROBE_REQUESTS u2
#define PROBE_REQUEST_COUNT u3
#define PROBE_TABLE u4
#include "RTGI/Screen.hlsli"

RWTexture2D<float3> IrradianceRW : register(u0);

namespace RTGI
{
	// Diffuse light of a pixel, without its albedo
	float3 GatherPixel(uint2 pixel)
	{
		float3 position, normal;
		if (!LoadSurface(pixel, position, normal))
			return 0.0;
		float3 surface = position + FrameBuffer::CameraPosAdjust.xyz, view = -normalize(position);
		// MarkProbesCS may never pick a pixel of a thin object. Neighbours share the work, and change places in every frame
		MarkProbe(surface, normal, view, ((pixel.x & 3) + (pixel.y & 3) * 4 + Frame * 5) % MARKS);

		float3 open = OpenNormal(pixel, position, normal);
		float longer = length(open);
		open /= longer;
		float3 sides[GATHER_DIRECTIONS] = { open, -open };
		Gathered gathered = GatherDirections(surface, normal, view, sides, true);
		// The square root of the light changes about linearly with the normal, see OpenNormal
		float3 front = sqrt(gathered.light[0]), back = sqrt(gathered.light[1]);
		float3 root = 0.5 * (front + back), turning = 0.5 * longer * (front - back);
		front = max(root + turning, 0.0);
		back = max(root - turning, 0.0);
		return lerp(front * front, back * back, LightFromBehind(pixel));
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	if (all(pixel < RTGI::Dimensions))
		IrradianceRW[pixel] = RTGI::GatherPixel(pixel);
}
