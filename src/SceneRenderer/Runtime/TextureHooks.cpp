// Fills the game texture registry's scene hooks (GpuTextures::SceneHooks) at static initialisation, before any texture is imported:
// the scene graph's texture gates and the CS_DCLF_STATS switch.
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "EnginePorts/Textures/GpuTextures.h"

namespace SceneRenderer
{
	namespace
	{
		[[maybe_unused]] const bool textureHooksSet = [] {
			DCLF::GpuTextures::sceneHooks = {
				.postGate = [](std::uint64_t a_texture, std::uint64_t a_revision, std::function<void()> a_run) {
					return SceneScheduler::Graph().PostTextureGate(a_texture, a_revision, std::move(a_run));
				},
				.describeWindow = [](std::uint64_t a_texture) { return SceneScheduler::Graph().DescribeTextureWindow(a_texture); },
				.statistics = [] { return DCLF::Diagnostics::Observe().stats; },
			};
			return true;
		}();
	}
}
