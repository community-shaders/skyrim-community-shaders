#ifndef __ORG_RESOURCES_DEPENDENCY_HLSL__
#define __ORG_RESOURCES_DEPENDENCY_HLSL__

// A shader's resource declarations and its push block, from one list. ORGModuleServices' shaders/OrgResources.hlsli explains the list and
// its kinds. The C++ side is src/RenderGraph/ShaderBindings.h.
//
// CS adds one kind, first in the list: X(SHARED, ConstantBuffer, Shared, 0), whose type, name and register are not used. It is the handles of
// the shared constant buffers (Common/NamespacedCBuffer.hlsli), in the order of src/RenderGraph/SharedConstants.h. A shader with it defines
// ORG_SHARED_CONSTANTS, and expands its push block before the shared headers and its own declarations after them.

#if defined(CS_ORG_BINDLESS) && !defined(ORG_BINDLESS)
#	define ORG_BINDLESS
#endif

#include "ORGModuleServices/OrgResources.hlsli"

#if defined(CS_ORG_BINDLESS)
#	define ORG_HANDLE_SHARED(T, N, R) \
		uint OrgHandle_FrameBuffer;    \
		uint OrgHandle_SharedData;     \
		uint OrgHandle_FeatureData;
#endif
#define ORG_RESOURCE_SHARED(T, N, R)

#endif  // __ORG_RESOURCES_DEPENDENCY_HLSL__
