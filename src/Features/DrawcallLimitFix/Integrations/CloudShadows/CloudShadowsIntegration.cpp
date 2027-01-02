#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "Snapshot/CoreFrame.h"

#include "Snapshot/Publication.h"
#include "State.h"

#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::CloudShadows
{
	namespace
	{
		// What the reflection's faces read: the occlusion, when this frame's ReflectionsPrepass ran with the full sky and a climate.
		std::string_view OcclusionId()
		{
			auto& cloudShadows = globals::features::cloudShadows;
			if (!cloudShadows.loaded || !globals::state->activeReflections || !cloudShadows.OcclusionCurrent())
				return {};
			const auto& snapshot = Snapshot::Current();
			const auto* frame = snapshot ? snapshot->Block<::CloudShadows::Block>() : nullptr;
			return frame && Snapshot::Core().fullSky && frame->climate ? CloudShadowsPasses::kOcclusionId : std::string_view{};
		}

		// The main view reads the last copy on any other frame too.
		std::string_view StandingOcclusionId()
		{
			auto& cloudShadows = globals::features::cloudShadows;
			return cloudShadows.loaded && cloudShadows.OcclusionCurrent() ? CloudShadowsPasses::kOcclusionId : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "cloud shadows occlusion", .textureRegister = 25, .faces = true, .graphResources = { CloudShadowsPasses::kOcclusionId }, .graphId = &OcclusionId, .standingGraphId = &StandingOcclusionId, .declared = org::runtime::NullViewKind::TextureCube });
			// Only the sky's own cloud draws read a self shadow (SkyNative.cpp). The scene renderer's draws read the null cubemap.
			a_context.RegisterFrameTexture({ .name = "cloud shadows self shadow", .textureRegister = 26, .faces = true, .declared = org::runtime::NullViewKind::TextureCube });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "cloud shadows", .install = &Install, .status = [] { return FeatureStatus(globals::features::cloudShadows); } };
	}
}
