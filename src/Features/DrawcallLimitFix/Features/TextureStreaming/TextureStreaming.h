#pragma once

// Joins the core in src/TextureStreaming, which knows nothing of DCLF, to DCLF: window builds as graph work, the swaps into material bindings,
// and the demand. All but the feedback pass run on the streaming worker's low-priority thread.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace TextureStreaming
{
	class DemandSink;
}

namespace DCLF::Features::Streaming
{
	Api::Feature Feature();

	/** @brief The finest footprint of each material's objects, measured by the shaders, else estimated. The streaming worker's thread. */
	void Demand(::TextureStreaming::DemandSink& a_sink);

}
