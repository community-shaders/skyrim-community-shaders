#pragma once

// Every pipeline DCLF creates and stage it compiles, for the diagnostic capture's pipelines.csv and stages.csv.

#include <ORGModuleServices/PipelineCensus.h>

namespace SceneRenderer::PipelineCensus
{
	using StageNote = org::services::PipelineCensus::StageNote;
	using PipelineNote = org::services::PipelineCensus::PipelineNote;

	/** @brief Logs each defect it finds once per pixel module. Any thread. */
	org::services::PipelineCensus& Census();
}
