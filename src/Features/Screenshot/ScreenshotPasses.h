#pragma once

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
 * @brief The Screenshot feature's clean scene, without the UI: a copy of kFRAMEBUFFER, or HDR's composite, at the UI stage's FrameGeneration
 * step, which a capture of that frame reads. Its texture is one texel until WantCleanScene asks for it. Render thread throughout.
 */
class ScreenshotPasses : public RenderGraph::Port<ScreenshotPasses>
{
public:
	static constexpr std::string_view kName = "Screenshot";

	struct Source
	{
		FrameAnchors::Texture texture;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		const char* description = "(none)";
		bool frame = true;  // the frame as it is shown, so HDR when HDR is on; false for an engine target
	};

	void Setup();

	/** @brief Every capture point: whether a capture or the crop preview wants the clean scene. */
	void WantCleanScene(bool a_wanted);

	/** @brief False until the revision that makes its texture is adopted. */
	bool CleanSceneReady() const;

	/** @brief After the ImageSpace chain, before the UI. Copies nothing before CleanSceneReady. */
	void SnapshotCleanScene();

	/** @brief Whether this frame's stage copies the clean scene. For what the same frame draws with it, such as the crop preview. */
	bool StagedCleanScene() const;

	/** @brief Whether this frame's copy was submitted. False for one whose stage was dropped, so a capture never saves an older scene. */
	bool HasFreshCleanScene() const;

	FrameAnchors::Texture CleanSceneTexture() const;

	/** @brief Whether the clean scene is the HDR composite: PQ, BT.2020. */
	bool CleanSceneIsHdr() const;

	~ScreenshotPasses();

private:
	friend class RenderGraph::Port<ScreenshotPasses>;
	ScreenshotPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
