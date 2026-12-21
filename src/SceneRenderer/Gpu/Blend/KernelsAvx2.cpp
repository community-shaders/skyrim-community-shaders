// The blend kernels for AVX2, eight lanes. Built with /arch:AVX2.

#include "SceneRenderer/Gpu/Blend/Vector256.h"

namespace SceneRenderer::Blend
{
	constinit const Kernels kAvx2 = TableOf<Octet>();
}
