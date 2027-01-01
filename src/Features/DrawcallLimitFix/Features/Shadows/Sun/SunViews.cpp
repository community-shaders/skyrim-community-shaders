#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"

#include "SceneRenderer/Extensions/SunVolume.h"

namespace DCLF::Features::Shadows::Sun
{
	SunFrame& SunBoard()
	{
		static SunFrame frame;
		return frame;
	}

	/** @brief The fit this render draws, or null without a sun, as in most interiors. Render thread. */
	static const SunFrame* DrawnFit()
	{
		const auto* set = Native::RenderSet();
		return set && set->sunFit && set->sunFit->valid ? set->sunFit.get() : nullptr;
	}
}

namespace SceneRenderer::Api
{
	void SampleSunCascades(SunCascadeSink& a_sink)
	{
		if (const auto* fit = DCLF::Features::Shadows::Sun::DrawnFit())
			for (const auto& cascade : fit->cascades)
				if (cascade.valid)
					a_sink.Put(cascade);
	}

	void SampleSunEntryPlanes(SunEntryPlanesSink& a_sink)
	{
		if (const auto* fit = DCLF::Features::Shadows::Sun::DrawnFit())
			a_sink.Put(fit->fullFrustum);
	}
}
