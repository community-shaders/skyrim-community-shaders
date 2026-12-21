#pragma once

// What the DCLF pass capture (Diagnostics/ReplayCapture) needs from the pipeline builds: which stages each pipeline was built from,
// and the CS_DCLF_STAGE_DUMP stage lines. The builds note them here; the capture reads them when it writes its dump.

#include <rhi.h>

#include <cstdint>
#include <string>

namespace DCLF::ReplayCapture
{
	/** @brief Whether CS_DCLF_CAPTURE is set on D3D12. Cheap after the first call. Any thread. */
	bool Enabled();

	/** @brief CS_DCLF_CAPTURE's directory, empty when the capture is off. */
	std::string Directory();

	/** @brief A pipeline's key in the notes: its handle's index and generation. */
	inline std::uint64_t HandleKey(rhi::PipelineHandle a_handle) { return (std::uint64_t(a_handle.generation) << 32) | a_handle.index; }

	/** @brief Which pulled stages a pipeline was built from, for the replay's offline compile. Any thread. */
	struct PipelineNote
	{
		std::string key;  // "vs 0000000F ps 13000019 flags 00000000"
		std::string vertexStage, pixelStage;  // StageKey of each, empty without that stage
	};
	void NotePipeline(rhi::PipelineHandle a_pipeline, PipelineNote a_note);

	/**
	 * @brief The key of a stage request, as NoteStageLine and PipelineNote name it. a_literals (ShaderStageSpec::literals) names the
	 * runtime descriptors a pulled stage was compiled for, a_depthTex (ShaderStageSpec::depthTex) its Z-prepass texture build,
	 * a_lateDepth (ShaderStageSpec::lateDepth) a colour build that keeps the late depth test, and a_depthAlpha
	 * (ShaderStageSpec::depthAlpha) a Z-prepass texture build that carries only the alpha test, and a_pixelView
	 * (ShaderStageSpec::pixelView) a view set's own build.
	 */
	std::string StageKey(bool a_pixel, bool a_depth, bool a_pulled, bool a_family, std::uint32_t a_descriptor, std::uint8_t a_literals = 0,
		std::uint32_t a_runtimeVertex = 0, std::uint32_t a_runtimePixel = 0, bool a_depthTex = false, bool a_lateDepth = false,
		bool a_depthAlpha = false, std::uint8_t a_pixelView = 0);

	/** @brief Keeps a CS_DCLF_STAGE_DUMP stage line (or the options line, with an empty key). Any thread. */
	void NoteStageLine(const std::string& a_key, std::string a_line);

	/** @brief A pipeline's note and its stages' lines, each line "null" when none was noted. */
	struct NotedPipeline
	{
		PipelineNote note;
		std::string vertexLine = "null", pixelLine = "null";
	};
	/** @brief The notes of the pipeline with key a_key (HandleKey). Any thread. */
	NotedPipeline NotesOf(std::uint64_t a_key);

	/** @brief The options line, empty when none was noted. Any thread. */
	std::string OptionsLine();
}
