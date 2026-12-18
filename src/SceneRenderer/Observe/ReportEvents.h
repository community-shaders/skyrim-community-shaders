#pragma once

// The points where Core hands work to the diagnostics' reports and captures. Diagnostics subscribes to them at Install (Hooks.h),
// so Core names no diagnostics code: with nothing subscribed each point costs one flag test.

#include "SceneRenderer/Api/EntryRanges.h"

#include <array>
#include <cstdint>
#include <span>

namespace SceneRenderer
{
	namespace Api
	{
		class PassContext;
		class PassOut;
	}
	namespace Scene
	{
		class Coordinator;
	}
}

namespace DCLF::Diagnostics
{
	/** @brief The frame's report lines are due. Render thread, Present, while DCLF runs. */
	struct RenderThreadReport
	{
		std::uint32_t frame;
	};

	/** @brief The GateReleases report point, for the frame's scene step. Render thread, frame start. */
	struct GateReleasesReport
	{
		std::uint32_t frame;
	};

	/** @brief A coordinator pass ended at sceneFrame. Coordinator. */
	struct ScenePassReport
	{
		SceneRenderer::Scene::Coordinator& store;
		std::uint32_t sceneFrame;
	};

	/** @brief Main pass pipeline statistics per frame, over samples frames each. */
	struct PassStatsReport
	{
		const std::array<std::array<std::uint64_t, 4>, 4>& totals;
		const std::array<std::uint32_t, 4>& samples;
	};

	/** @brief The colour commits whose sun test ran without the sun's cascades since the last report. */
	struct ColourSunTestReport
	{
		std::uint32_t empty;
	};

	/** @brief A shape's entry ranges changed, for the mesh history. */
	struct EntryRangesChanged
	{
		const void* shape;
		std::span<const SceneRenderer::Api::EntryRange> ranges;
	};

	/**
	 * @brief The object picture's pass (diag.object-picture). Diagnostics sets both at Install; while they are null the depth epoch
	 * never asks for the picture.
	 */
	struct ObjectPictureHooks
	{
		bool (*wanted)() = nullptr;
		void (*emit)(const SceneRenderer::Api::PassContext& a_context, SceneRenderer::Api::PassOut& a_out) = nullptr;
	};
	inline ObjectPictureHooks objectPicture;
}
