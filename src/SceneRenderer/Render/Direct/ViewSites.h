#pragma once

// The CPU-driven pipeline's draws of the views that have epochs of their own in the GPU path. The depth site draws the reflection faces
// and first-person depth after main depth, and the first-person colour site draws what that depth culled.

#include "SceneRenderer/Render/Direct/Direct.h"

#include <rhi.h>

#include <cstdint>
#include <memory>
#include <span>

namespace SceneRenderer::Draws
{
	struct RevisionShapes;
	struct ViewFrame;
	struct ViewResources;
}

namespace SceneRenderer::Direct
{
	/** @brief A face's draw family draw, such as the reflection's tree LOD. */
	struct HostedFaceDraw
	{
		std::uint32_t family = 0;  // Api::DrawFamily
		std::uint32_t face = 0;
		RenderGraph::BufferRef row;
		rhi::ResourceHandle list{};  // the adopted set's version, culled when the site opens
		rhi::PipelineHandle pipeline{};
		rhi::CommandSignatureHandle signature{};
	};

	/** @brief A hosted view's commit inside the depth commit, which its site draws from. */
	struct HostedViewCommit
	{
		ViewType type = ViewType::ViewSetFirst;
		std::shared_ptr<const Draws::ViewFrame> shape;  // the revision's, which it committed against
		std::shared_ptr<Draws::ViewResources> resources;
		std::span<const CullView> faces;  // per drawn face
		std::span<const HostedFaceDraw> families;
		std::shared_ptr<const void> keep;  // keeps the families' list versions alive
	};

	/** @brief Render thread, inside the depth commit. The depth site takes the view when it opens. */
	void HostedViewCommitted(const HostedViewCommit& a_commit);

	/** @brief Render thread, inside the first-person colour epoch. Opens its site, false without this frame's first-person depth. */
	bool FirstPersonColourReached();
}

namespace SceneRenderer::Direct::detail
{
	struct FrameSlot;
	struct SiteRun;

	/** @brief Render thread, between NewRun and the depth run's culls, which the hosted views ride along with. */
	void AttachHostedViews(FrameSlot& a_slot, SiteRun& a_depth);
}
