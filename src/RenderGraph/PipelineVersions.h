#pragma once

#include <cstdint>

namespace org
{
	class GraphHost;
}

/**
* @brief Shader hot reload's pipeline versions. Every graph build pins the registry generation it is made at, and its recordings bind each
* live pipeline's version at that pin, which keeps it alive. The revision that carries a new ShaderGeneration is adopted once
* every graph is rebuilt; frames keep the old versions until then, and nothing waits on the render thread.
*/
namespace RenderGraph::PipelineVersions
{
	/** @brief Before any graph is built: every graph build pins the generation it is made at. */
	void Attach(org::GraphHost& a_host);

	/** @brief Render owner, once at setup. Installs ShaderGeneration's input producer. */
	void Install();

	/** @brief Any thread. 0 before the first reload's adoption. */
	std::uint64_t Adopted();
}
