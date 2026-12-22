#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief New Feature's render graph work: one compute pass that scales the world colour's saturation at PostComposite.
*
* Render owner throughout. A setup failure is fatal, since a graph mode has no other path. Keep this header free of ORG and Vulkan
* includes.
*/
class ORGNewFeature : public RenderGraph::Port<ORGNewFeature>
{
public:
	static constexpr std::string_view kName = "New Feature";

	/** @brief At SetupResources. @return Whether the graph path runs: false only in plain D3D11, where this feature does nothing. */
	bool Setup();
	~ORGNewFeature();

private:
	friend class RenderGraph::Port<ORGNewFeature>;
	ORGNewFeature();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
