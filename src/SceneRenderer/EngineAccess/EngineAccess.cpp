#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include "RenderGraph/Fatal.h"

namespace SceneRenderer::Engine::detail
{
	void UnknownOffset(std::uint64_t a_ae, std::uint64_t a_se)
	{
		RenderGraph::Fatal("engine address",
			fmt::format("Address Library id AE {} / SE {} is not known on this game version, but code uses it", a_ae, a_se));
	}
}
