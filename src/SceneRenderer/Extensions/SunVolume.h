#pragma once

// Each value is written from Core's ShadowCameras math exactly as the latch and the shadow inputs read it.

#include "SceneRenderer/Api/SunVolume.h"

#include <cstdint>
#include <vector>

namespace SceneRenderer::Draws
{
	struct GpuCascade;
	struct SunEntryProcess;
}

namespace DCLF::ShadowCameras
{
	struct Camera;
	struct Planes;
}

namespace SceneRenderer::Api
{
	// One GpuCascade per put, in order. Planes 0-5 are the cull, 6-11 the caster volume.
	class SunCascadeSink
	{
	public:
		explicit SunCascadeSink(std::vector<Draws::GpuCascade>& a_out) :
			out(a_out) {}

		void Put(const DCLF::ShadowCameras::Camera& a_cascade);

	private:
		std::vector<Draws::GpuCascade>& out;
	};

	// One SunEntryProcess per put, in order: the full-frustum planes.
	class SunEntryPlanesSink
	{
	public:
		explicit SunEntryPlanesSink(std::vector<Draws::SunEntryProcess>& a_out) :
			out(a_out) {}

		void Put(const DCLF::ShadowCameras::Planes& a_planes);

	private:
		std::vector<Draws::SunEntryProcess>& out;
	};
}
