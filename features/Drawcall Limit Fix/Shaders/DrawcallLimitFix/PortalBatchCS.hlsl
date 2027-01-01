#include "Common/LinearDispatch.hlsli"
#include "DrawcallLimitFix/PortalPrograms.hlsli"
#include "DrawcallLimitFix/PortalQueries.hlsli"
#include "SceneRenderer/BuildDrawsLatch.hlsli"

cbuffer PortalBatchConstants : register(b0)
{
	uint QueriesIndex;
	uint ResultsIndex;
	uint QueryCount;
	// The depth latch, whose portalProgramsIndex names the frame's programs.
	uint LatchIndex;
	uint LatchOffset;
	uint3 Padding;
}

// One thread per query against its own program: 1 in view, 0 culled, -1 no program.
[numthreads(64, 1, 1)] void Inline(uint3 id : SV_DispatchThreadID) {
	const uint index = LinearThread(id.xy, 64);
	if (index >= QueryCount)
		return;
	StructuredBuffer<PortalQuery> queries = ResourceDescriptorHeap[QueriesIndex];
	const PortalQuery query = queries[index];
	RWStructuredBuffer<uint2> results = ResourceDescriptorHeap[ResultsIndex];
	if ((query.Flags & kPortalQueryJudged) != 0u) {
		results[query.Destination] = uint2(query.Generation, query.Program);
		return;
	}
	ByteAddressBuffer programs = ResourceDescriptorHeap[BuildDrawsLatchAt(LatchIndex, LatchOffset).portalProgramsIndex];
	const int verdict = PortalTest(programs, query.Program, query.Bound.xyz, query.Bound.w,
		(query.Flags & kPortalNodeAlwaysDraw) != 0, (query.Flags & kPortalNodePreprocessed) != 0, (query.Flags & kPortalNodeNotVisible) != 0);
	results[query.Destination] = uint2(query.Generation, asuint(verdict));
}
