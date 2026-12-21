// The blend kernels for any x64 CPU: SSE2, four lanes.

#include "SceneRenderer/Gpu/Blend/KernelBody.h"

namespace SceneRenderer::Blend
{
	constinit const Kernels kSse = TableOf<Quad>();
}
