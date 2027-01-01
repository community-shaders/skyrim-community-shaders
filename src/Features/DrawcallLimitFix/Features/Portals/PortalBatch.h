#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include <memory>
#include <string>

namespace SceneRenderer::Api
{
	class SceneResourcesSetup;
}
namespace SceneRenderer::Draws
{
	struct Resources;
	struct SceneBuffers;
}
namespace org
{
	class RenderPass;
}
namespace DCLF::Features::Portals
{
	/** @brief Owned by the scene. The query-indexed buffers grow as one unit group with their producer's rows. */
	struct Batch
	{
		std::string name;
		Draws::Versioned queries, results;
		std::shared_ptr<const ComputeProgram> program;
	};
	std::shared_ptr<Batch> CreateBatch(const Api::SceneResourcesSetup& a_setup, std::string a_name);
	/** @brief The pass that tests each query against its own program. */
	std::shared_ptr<org::RenderPass> MakeBatchPass(std::shared_ptr<Draws::Resources> a_resources, std::shared_ptr<const Batch> a_batch,
		RenderGraphRuntime::Segment a_segment);
}
