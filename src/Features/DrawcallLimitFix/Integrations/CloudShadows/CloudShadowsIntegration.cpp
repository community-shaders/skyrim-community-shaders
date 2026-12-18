// Cloud Shadows: its occlusion cubemap (t25) and self-shadowing input (t26) as frame textures. Callbacks read the feature live.

#include "Features/DrawcallLimitFix/Integrations/CloudShadows/CloudShadows.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/Publication.h"

#include "State.h"

#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Integrations::CloudShadows
{
	namespace
	{
		// The view ReflectionsPrepass binds at t25, a persistent copy of the last cloud layer.
		// Only on a frame whose water reflection ran that prepass with the full sky and a climate, and while the capture window is current.
		// Otherwise the captured view, which BindOcclusion leaves null while the window is not current.
		// On the ORG path the view is the published cubemap's export, so commits read it ordered after its copy.
		bool Bound()
		{
			auto& cloudShadows = globals::features::cloudShadows;
			if (!cloudShadows.loaded || !globals::state->activeReflections || !cloudShadows.OcclusionSRV() || !cloudShadows.OcclusionCurrent())
				return false;
			// The sky's mode and climate as the update's capture took them.
			const auto& snapshot = Snapshot::Current();
			const auto* frame = snapshot ? snapshot->Block<::CloudShadows::Block>() : nullptr;
			return frame && Snapshot::Core().fullSky && frame->climate;
		}

		void* CloudOcclusionView()
		{
			return Bound() ? globals::features::cloudShadows.OcclusionSRV() : nullptr;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "cloud shadows occlusion", .textureRegister = kCloudOcclusionRegister,
				.view = &CloudOcclusionView, .capturedWhenNull = true, .graphResources = { ORGCloudShadows::kOcclusionId } });
			// t26 has no view of its own. The colour commit reads the captured view and the faces null.
			// After the reflections capture that view is the occlusion cubemap, which on the ORG path is the published export.
			a_context.RegisterFrameTexture({ .name = "cloud shadows self shadow", .textureRegister = kSelfShadowRegister,
				.graphResources = { ORGCloudShadows::kOcclusionId } });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "cloud shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::cloudShadows); } };
	}
}
