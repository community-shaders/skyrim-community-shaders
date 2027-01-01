#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/RunReadbackPass.h>

namespace SceneRenderer::Draws
{
	std::shared_ptr<org::RenderPass> MakeEventReadbackPass(std::shared_ptr<SceneBuffers> a_scene, Versioned a_events, std::shared_ptr<org::RunReadback> a_list)
	{
		// The pass keeps the scene alive as long as it may copy its list.
		auto source = [scene = std::move(a_scene), events = a_events](org::PassBuilder& a_builder) { return a_builder.CopySource(*events); };
		auto items = [events = std::move(a_events)](const org::PassPrepareContext& a_preparation) {
			return static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, events));
		};
		return org::MakeRunReadbackListPass(std::move(a_list), std::move(source), std::move(items));
	}
}
