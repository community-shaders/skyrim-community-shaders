#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Features/IBL.h"
#include "Features/IBL/IBLPasses.h"

#include <Render/Runtime/NullViews.h>

namespace DCLF::Integrations::IBL
{
	namespace
	{
		// While IBL is off for the scene the shared data turns it off, so no shader samples them.
		template <const std::string_view& Id>
		std::string_view LoadedId()
		{
			return globals::features::ibl.loaded ? Id : std::string_view{};
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameTexture({ .name = "ibl environment", .textureRegister = 76, .faces = true, .graphResources = { IBLPasses::kEnvId }, .graphId = &LoadedId<IBLPasses::kEnvId> });
			a_context.RegisterFrameTexture({ .name = "ibl sky", .textureRegister = 77, .faces = true, .graphResources = { IBLPasses::kSkyId }, .graphId = &LoadedId<IBLPasses::kSkyId> });
			a_context.RegisterFrameTexture({ .name = "ibl static diffuse", .textureRegister = 78, .faces = true, .graphResources = { ::IBL::kStaticDiffuseId }, .graphId = &LoadedId<::IBL::kStaticDiffuseId>, .declared = org::runtime::NullViewKind::TextureCube });
			a_context.RegisterFrameTexture({ .name = "ibl static specular", .textureRegister = 79, .faces = true, .graphResources = { ::IBL::kStaticSpecularId }, .graphId = &LoadedId<::IBL::kStaticSpecularId>, .declared = org::runtime::NullViewKind::TextureCube });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "image based lighting", .install = &Install, .status = [] { return FeatureStatus(globals::features::ibl); } };
	}
}
