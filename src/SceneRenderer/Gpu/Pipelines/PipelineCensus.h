#pragma once

// DCLF's census of every pipeline it creates and every stage it compiles (OMS PipelineCensus), for the diagnostic capture's
// pipelines.csv and stages.csv and the check of each pipeline's fragment stage against its depth state.

#include <ORGModuleServices/PipelineCensus.h>

namespace SceneRenderer::PipelineCensus
{
	using StageNote = org::services::PipelineCensus::StageNote;
	using PipelineNote = org::services::PipelineCensus::PipelineNote;

	/** @brief The session's census, which logs each defect it finds once per pixel module. Any thread. */
	org::services::PipelineCensus& Census();
}
