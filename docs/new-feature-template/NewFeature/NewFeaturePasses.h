#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief New Feature's render graph work: one compute pass that scales the world colour's saturation at PostComposite.
*
* Render owner throughout. A setup failure is fatal, since nothing else can draw the effect. Keep this header free of ORG and Vulkan
* includes.
*/
class NewFeaturePasses : public RenderGraph::Port<NewFeaturePasses>
{
public:
	static constexpr std::string_view kName = "New Feature";

	/** @brief At SetupResources. Always true: a failure stops the game. */
	bool Setup();
	~NewFeaturePasses();

private:
	friend class RenderGraph::Port<NewFeaturePasses>;
	NewFeaturePasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
