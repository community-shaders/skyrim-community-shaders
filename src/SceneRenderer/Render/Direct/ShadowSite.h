#pragma once

// The CPU-driven pipeline's shadow site, at shadow-maps.after. Each view is culled on DCLF's pool and drawn into its map's slice with
// direct draws.

#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"

#include <cstdint>
#include <memory>
#include <span>

namespace org::services
{
	class NamedVersions;
}

namespace SceneRenderer::Draws
{
	struct ShadowFrame;
	struct ShadowResources;
}

namespace SceneRenderer::Direct
{
	/** @brief One view the shadow commit latched. */
	struct ShadowSiteView
	{
		ViewType type = ViewType::Sun;
		std::uint32_t slot = 0;   // the CullView's viewIndex
		std::uint32_t index = 0;  // into ShadowFrame::views
		Draws::BuildDrawsLatch latch{};
	};

	struct ShadowCommitInputs
	{
		std::shared_ptr<const Draws::ShadowFrame> shape;  // the commit wrote against it
		std::shared_ptr<Draws::ShadowResources> resources;
		const org::services::NamedVersions* adopted = nullptr;  // held by the execution's owner
		std::span<const ShadowSiteView> views;
		std::span<const Draws::SunEntryProcess> sunEntry;  // clamped
	};

	/** @brief Render thread, inside the shadow epoch's commit. The views are culled once the frame's cull frame is in. */
	void ShadowCommitted(const ShadowCommitInputs& a_inputs);

}
