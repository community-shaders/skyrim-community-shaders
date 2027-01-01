#ifndef __LINEAR_DISPATCH_DEPENDENCY_HLSL__
#define __LINEAR_DISPATCH_DEPENDENCY_HLSL__

// Dispatches over a list whose length has no small limit (src/RenderGraph/LinearDispatch.h): the groups wrap into rows of 65535 along Y.

static const uint kMaxGroupsPerAxis = 65535;  // Mirrors kMaxGroupsPerAxis

/// The element of SV_DispatchThreadID's xy in groups of groupThreads threads along X. The last row runs past the list: skip those elements.
uint LinearThread(uint2 thread, uint groupThreads)
{
	return thread.x + thread.y * (groupThreads * kMaxGroupsPerAxis);
}

#endif  // __LINEAR_DISPATCH_DEPENDENCY_HLSL__
