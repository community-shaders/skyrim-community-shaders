// Shadows/Local: the Spot, Point and Focus sources and the kept lights' views.

#include "SceneRenderer/Extensions/ShadowViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/FocusViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/LightViews.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Local/Local.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Local
{
	namespace
	{
		/** @brief Computes a kept spot or point light's views. */
		void LightKept(const Api::ShadowLightKept& a_light) { LightViews::Get().Update(a_light.light); }

		/** @brief Stamps the main portal walk, which Main::Update ran before this step was taken, with the step: the light contexts carry it too. */
		void PointFrameStart(std::uint32_t a_frame) { PortalViews::Get().StampMainStep(a_frame); }

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterShadowSource({ .source = Api::ShadowSource::Spot, .camera = &LightCamera, .lightKept = &LightKept });
			a_context.RegisterShadowSource({ .source = Api::ShadowSource::Point, .camera = &LightCamera, .lightKept = &LightKept, .frameStart = &PointFrameStart });
			a_context.RegisterShadowSource({ .source = Api::ShadowSource::Focus, .camera = &FocusCamera, .focusTargets = &FocusTargets });
		}
	}

	Api::Feature Feature()
	{
		return { .name = "local shadows", .install = &Install };
	}
}
