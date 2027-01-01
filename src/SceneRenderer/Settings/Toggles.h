#pragma once

#include "SceneRenderer/Settings/Switches.h"
#include "Utils/Setting.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace SceneRenderer
{
	/** @brief Which pipeline draws a cell (Draws::CpuPipelineForCell). A device without counted indirect draws always takes Cpu. */
	enum class Pipeline : std::uint8_t
	{
		Auto,  // interiors CPU-driven, exteriors GPU-driven unless the GPU runs that pipeline badly
		Gpu,
		Cpu,
	};

	/** @brief The shader's cull flags hold the numbers. */
	enum class CullMode : std::uint8_t
	{
		Off,
		Frustum,
		Occlusion,  // the frustum, then the HZB
	};

	/** @brief In settings, test commands and reports: "auto", "gpu" or "cpu". */
	std::string_view PipelineName(Pipeline a_pipeline);

	std::optional<Pipeline> PipelineOf(std::string_view a_name);

	/** @brief A Direct::ViewType's name in reports, or empty past the last. */
	std::string_view CpuViewName(std::size_t a_view);

	/**
	 * @brief The requested pipeline. The frame revision that carries a change adopts it, and the graph conditions made there follow it
	 * (Draws::UpdateGraphConditions). Starts as SeededPipeline.
	 */
	CS::Setting<Pipeline>& PipelineSetting();

	/** @brief CS_DCLF_PIPELINE's pipeline, or Auto. */
	Pipeline SeededPipeline();

	/** @brief CS_DCLF_CULL's mode, or Occlusion. Any thread; it never changes. */
	CullMode ConfiguredCull();
}
