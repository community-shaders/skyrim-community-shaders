// The blend kernels for AVX, eight lanes. Built with /arch:AVX.

#include "SceneRenderer/Gpu/Blend/Vector256.h"

namespace SceneRenderer::Blend
{
	constinit const Kernels kAvx = TableOf<Octet>();
}
