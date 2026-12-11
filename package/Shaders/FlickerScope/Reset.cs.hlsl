// FlickerScope: the run's readback header, zeroed with the run's stamp, before the ingest and detect passes add to it.

#include "Common/OrgResources.hlsli"
#include "FlickerScope/Common.hlsli"

#define RESET_RESOURCES(X)                               \
	X(UAV, RWStructuredBuffer<uint>, ListBuffer, 0) \
	X(LATCH, FrameConstants, Frame, 0)
ORG_PUSH_BLOCK(RESET_RESOURCES(ORG_HANDLE))
RESET_RESOURCES(ORG_RESOURCE)

[numthreads(64, 1, 1)] void main(uint tid : SV_DispatchThreadID)
{
	for (uint i = tid; i < FS_HEADER_WORDS; i += 64)
		ListBuffer[i] = i == FS_STAMP ? Frame.Run.x : 0;
}
