#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief The deferred composite as a compute pass at its anchor. Other features' outputs are read by their published ids, so the read is
* ordered after the writes; one that is not published reads the null descriptor. Render thread.
*/
class DeferredComposite : public RenderGraph::Port<DeferredComposite>
{
public:
	static constexpr std::string_view kName = "Deferred composite";

	/** @brief At Deferred::SetupResources. A failure is fatal. */
	void Setup();

	~DeferredComposite();

private:
	friend class RenderGraph::Port<DeferredComposite>;
	DeferredComposite();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
