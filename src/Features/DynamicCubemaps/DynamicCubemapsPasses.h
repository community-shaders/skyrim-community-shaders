#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief Dynamic Cubemaps' update pipeline on the render graph.
*
* The feature's state machine spreads each cubemap over three frames, but every frame has the same passes, and the commit opens the
* gate entries of this frame's step. Render thread throughout.
*/
class DynamicCubemapsPasses : public RenderGraph::Port<DynamicCubemapsPasses>
{
public:
	static constexpr std::string_view kName = "Dynamic Cubemaps";

	// The published ids.
	static constexpr std::string_view kEnvId = "DynamicCubemaps::Env";
	static constexpr std::string_view kEnvReflectionsId = "DynamicCubemaps::EnvReflections";
	static constexpr std::string_view kEnvBC6HId = "DynamicCubemaps::EnvTextureBC6H";
	static constexpr std::string_view kEnvReflectionsBC6HId = "DynamicCubemaps::EnvReflectionsBC6H";

	void Setup();

	/** @brief The programs reload with every live pipeline, so only the step in flight is dropped. */
	void ClearShaderCache();
	~DynamicCubemapsPasses();

private:
	friend class RenderGraph::Port<DynamicCubemapsPasses>;
	DynamicCubemapsPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
