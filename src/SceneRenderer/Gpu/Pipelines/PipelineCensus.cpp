#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"

namespace SceneRenderer::PipelineCensus
{
	org::services::PipelineCensus& Census()
	{
		// Never destroyed, because pipeline builds may still run while the process tears down.
		static auto* census = new org::services::PipelineCensus([](std::string_view a_pipeline, std::uint64_t a_pixelModule, std::string_view a_finding) {
			logger::warn("[DCLF] pipeline {}, PS module {:016X}: {}", a_pipeline, a_pixelModule, a_finding);
		});
		return *census;
	}
}
