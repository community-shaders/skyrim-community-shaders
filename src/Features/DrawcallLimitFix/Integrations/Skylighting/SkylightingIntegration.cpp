#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "Snapshot/CoreFrame.h"

#include "State.h"

#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::Skylighting
{
	namespace
	{
		// Whether this frame's Prepass updates the volumes: outside the map menu under the full sky.
		bool Updates()
		{
			if (!globals::features::skylighting.loaded || globals::state->isMapMenuOpen)
				return false;
			return Snapshot::Core().fullSky;
		}

		template <const std::string_view& Id>
		std::string_view UpdatedId()
		{
			return Updates() ? Id : std::string_view{};
		}

		// A frame without an update leaves the main view the volumes as the last update left them. The map menu shows another place,
		// so it reads null.
		template <const std::string_view& Id>
		std::string_view StandingId()
		{
			return globals::features::skylighting.loaded && !globals::state->isMapMenuOpen ? Id : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			const auto add = [&]<const std::string_view & Id>(std::string_view a_name, std::uint32_t a_register, org::runtime::NullViewKind a_declared) {
				a_context.RegisterFrameTexture({ .name = a_name, .textureRegister = a_register, .faces = true, .graphResources = { Id }, .graphId = &UpdatedId<Id>, .standingGraphId = &StandingId<Id>, .declared = a_declared });
			};
			add.operator()<SkylightingPasses::kProbeArrayId>("skylighting probes", 50, org::runtime::NullViewKind::Texture3D);
			add.operator()<SkylightingPasses::kShadowVisibilityId>("skylighting shadow visibility", 53, org::runtime::NullViewKind::Texture3D);
			add.operator()<SkylightingPasses::kCoverageId>("skylighting coverage", 51, org::runtime::NullViewKind::Texture3D);
			add.operator()<SkylightingPasses::kZenithId>("skylighting zenith", 52, org::runtime::NullViewKind::Texture2D);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "skylighting", .install = &Install, .status = [] { return FeatureStatus(globals::features::skylighting); } };
	}
}
