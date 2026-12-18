// Fills the game texture registry's scene hooks (GpuTextures::SceneHooks) at static initialisation, before any texture is imported:
// the scene graph's texture gates and the CS_DCLF_STATS switch.
#include "Features/DrawcallLimitFix/Core/Observe/Observation.h"
#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"
#include "RenderGraph/Engine/Textures/GpuTextures.h"

namespace DCLF
{
	namespace
	{
		[[maybe_unused]] const bool textureHooksSet = [] {
			GpuTextures::sceneHooks = {
				.postGate = [](std::uint64_t a_texture, std::uint64_t a_revision, std::function<void()> a_run) {
					return SceneScheduler::Graph().PostTextureGate(a_texture, a_revision, std::move(a_run));
				},
				.describeWindow = [](std::uint64_t a_texture) { return SceneScheduler::Graph().DescribeTextureWindow(a_texture); },
				.statistics = [] { return Diagnostics::Observe().stats; },
			};
			return true;
		}();
	}
}
