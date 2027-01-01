#include "SceneRenderer/Extensions/SunVolume.h"
#include "SceneRenderer/Render/Internal.h"

#include <cstring>

namespace SceneRenderer::Api
{
	void SunCascadeSink::Put(const DCLF::ShadowCameras::Camera& a_cascade)
	{
		auto& cascade = out.emplace_back();
		for (std::uint32_t p = 0; p < 6; ++p) {
			std::memcpy(cascade.planes[p], a_cascade.cull.plane[p].data(), sizeof(float) * 4);
			std::memcpy(cascade.planes[6 + p], a_cascade.caster.plane[p].data(), sizeof(float) * 4);
		}
		cascade.masks[0] = a_cascade.cull.mask;
		cascade.masks[1] = a_cascade.caster.mask;
	}

	void SunEntryPlanesSink::Put(const DCLF::ShadowCameras::Planes& a_planes)
	{
		auto& process = out.emplace_back();
		for (std::uint32_t p = 0; p < 6; ++p)
			for (std::uint32_t i = 0; i < 4; ++i)
				process.planes[p][i] = a_planes.plane[p][i];
		process.mask = a_planes.mask;
	}
}
