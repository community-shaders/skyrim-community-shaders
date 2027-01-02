#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief Screen Space GI as compute passes at the DeferredPasses anchor.
*
* Each dispatch goes through its run gate entry, which the commit opens with this frame's group counts, so a kept recording follows the
* render size. The composite's inputs are four published textures, which are one zero texel while SSGI is off or a flat world map is open.
* A reset of the history is a flag in the constants (Frame::TemporalHistory): the disocclusion pass is its only reader, and it takes
* nothing from the history then. Render thread throughout.
*/
class ScreenSpaceGIPasses : public RenderGraph::Port<ScreenSpaceGIPasses>
{
public:
	static constexpr std::string_view kName = "Screen Space GI";

	// The composite's inputs (t10-t13).
	static constexpr std::string_view kAoId = "SSGI::CompositeAO";
	static constexpr std::string_view kYId = "SSGI::CompositeIlY";
	static constexpr std::string_view kCoCgId = "SSGI::CompositeIlCoCg";
	static constexpr std::string_view kSpecularId = "SSGI::CompositeSpecular";

	void Setup();

	/** @brief Before the frame's DeferredPasses anchor. Notes whether a flat world map is open, which turns SSGI off. */
	void Prepass();

	~ScreenSpaceGIPasses();

private:
	friend class RenderGraph::Port<ScreenSpaceGIPasses>;
	ScreenSpaceGIPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
