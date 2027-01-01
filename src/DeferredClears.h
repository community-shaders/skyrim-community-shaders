#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/** @brief The G-buffer clears as one render pass, last at the Prepass anchor. Render thread. */
class DeferredClears : public RenderGraph::Port<DeferredClears>
{
public:
	static constexpr std::string_view kName = "Deferred clears";

	/** @brief At Deferred::SetupResources, once the targets exist. A failure is fatal. */
	void Setup();

	~DeferredClears();

private:
	friend class RenderGraph::Port<DeferredClears>;
	DeferredClears();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
