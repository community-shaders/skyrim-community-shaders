#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Shadows.h"

#include "Deferred.h"

namespace DCLF::Features::Shadows
{
	namespace
	{
		// t98: DirectionalShadowLights, one Deferred::DirectionalShadowLightData.
		constexpr std::uint32_t kShadowLightRegister = 98;

		std::span<const std::byte> ShadowLight()
		{
			return std::as_bytes(std::span(&Deferred::Sun().light, 1));
		}

		void Install(Api::InstallContext& a_context)
		{
			Engine::RegisterPasses(a_context);
			Engine::InstallCasterHooks();
			a_context.RegisterFrameData({ .name = "directional shadow light", .textureRegister = kShadowLightRegister, .stride = sizeof(Deferred::DirectionalShadowLightData), .elements = 1, .contents = &ShadowLight });
		}
	}

	Api::Feature Feature()
	{
		return { .name = "shadows", .install = &Install, .preflight = &Engine::PreflightCasterHooks };
	}
}
