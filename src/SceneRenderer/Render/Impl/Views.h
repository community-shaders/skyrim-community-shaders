#pragma once

#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"
#include "SceneRenderer/Render/Payload/MainPayload.h"
#include "SceneRenderer/Render/Revision/Epochs.h"

// Included by Impl.h, before the struct.

namespace SceneRenderer
{
	struct ImplViews
	{
		std::array<ViewEpochState, kViews> viewStates;
		ViewEpochState& View(ViewKind a_kind) { return viewStates[ViewIndex(a_kind)]; }
		const ViewEpochState& View(ViewKind a_kind) const { return viewStates[ViewIndex(a_kind)]; }
		float DepthRangeOf(ViewKind a_kind) const
		{
			const float range = View(a_kind).depthRange;
			return range > 0.0f ? range : Extensions::ViewEntryOf(a_kind).shape.depthRange;
		}
		// The view work the depth commit runs inside its execution, and the host's commit while that work runs.
		const std::function<void()>* hostedWork = nullptr;
		struct HostedCommit
		{
			std::uint32_t host = kNoEpoch;
			std::vector<std::shared_ptr<const void>>* owners = nullptr;
			std::uint32_t drawn = 0;
		};
		HostedCommit hostedCommit;
		std::array<std::vector<rhi::PipelineHandle>, kViews> viewRevisionPipelines;
		// Per trees view, since each has its own target formats.
		std::array<std::array<rhi::PipelineHandle, Extensions::kDrawFamilies>, kViews> viewRevisionFaces{};
		std::vector<std::uint8_t> viewForwardSlots;
	};
}
