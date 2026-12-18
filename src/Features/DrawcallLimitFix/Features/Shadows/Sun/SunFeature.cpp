// Shadows/Sun: the Sun source and the sun volume, from the board SunViews fills.

#include "Features/DrawcallLimitFix/Features/Shadows/Sun/Sun.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Sun
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterShadowSource({ .source = Api::ShadowSource::Sun, .camera = &SunCamera });
			a_context.RegisterSunVolume({ .name = "sun views", .cascades = &SampleSunCascades, .entryPlanes = &SampleSunEntryPlanes });
		}
	}

	Api::Feature Feature()
	{
		return { .name = "sun shadows", .install = &Install };
	}
}
