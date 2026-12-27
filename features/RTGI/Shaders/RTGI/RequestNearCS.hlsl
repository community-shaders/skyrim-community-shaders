#define PROBE_TABLE u0
#define PROBE_REQUESTS u1
#define PROBE_REQUEST_COUNT u2
#include "RTGI/Gather.hlsli"

// Requests probes for the box around the camera, so that light is ready when the camera turns
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	int3 local = int3(index % uint(RTGI::NEAR_COUNTS.x), index / uint(RTGI::NEAR_COUNTS.x) % uint(RTGI::NEAR_COUNTS.y), index / uint(RTGI::NEAR_COUNTS.x * RTGI::NEAR_COUNTS.y));
	RTGI::Request(RTGI::TablePlace(RTGI::NearCorner + local), false);
}
