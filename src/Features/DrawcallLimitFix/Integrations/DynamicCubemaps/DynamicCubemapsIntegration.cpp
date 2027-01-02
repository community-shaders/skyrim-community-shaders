#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/DynamicCubemaps.h"
#include "Features/DynamicCubemaps/DynamicCubemapsPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::DynamicCubemaps
{
	namespace
	{
		// The cubemap the last frame's PostDeferred picked: the state it picks by is reset at every Present. Empty when it picked none.
		std::string_view ReflectionsId()
		{
			const auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			return dynamicCubemaps.loaded ? dynamicCubemaps.boundReflectionsId : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "dynamic cubemaps reflections", .textureRegister = 30, .faces = true, .graphResources = { DynamicCubemapsPasses::kEnvReflectionsBC6HId, DynamicCubemapsPasses::kEnvBC6HId }, .graphId = &ReflectionsId, .declared = org::runtime::NullViewKind::TextureCube });
			a_context.RegisterFrameTexture({ .name = "dynamic cubemaps environment", .textureRegister = 31, .faces = true, .graphResources = { DynamicCubemapsPasses::kEnvBC6HId }, .declared = org::runtime::NullViewKind::TextureCube });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "dynamic cubemaps", .install = &Install, .status = [] { return FeatureStatus(globals::features::dynamicCubemaps); } };
	}
}
