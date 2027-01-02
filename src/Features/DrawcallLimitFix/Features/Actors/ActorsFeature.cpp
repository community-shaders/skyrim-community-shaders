#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "ShaderCache.h"

#include <cstdint>

namespace DCLF::Features::Actors
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;

		void Install(Api::InstallContext& a_context)
		{
			// Face part positions come from Features/Faces.
			for (const auto technique : { Technique::FacegenRGBTint, Technique::Facegen, Technique::Hair, Technique::Eye })
				a_context.RegisterTechnique({ .technique = static_cast<std::uint32_t>(technique) });
			RegisterActorRate(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { "actors", &Install, &InstallEngineEvents };
	}
}
