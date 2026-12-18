#pragma once

// Every pipeline DCLF creates and every stage it compiles, kept for the session so a diagnostic capture can name what a GPU
// profile shows (pipelines.csv, stages.csv), and a check of each pipeline's fragment stage against its depth state.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace SceneRenderer::PipelineCensus
{
	/** @brief What a fragment stage does that decides when the GPU can test depth. Read from SPIR-V only. */
	struct FragmentFacts
	{
		bool known = false;         // a SPIR-V module that parsed. DXIL modules are not read.
		bool earlyTests = false;    // EarlyFragmentTests ([earlydepthstencil])
		bool writesMemory = false;  // stores through storage buffer, physical or image pointers, image writes or atomics
		bool discards = false;      // OpKill, OpTerminateInvocation or OpDemoteToHelperInvocation
		bool exportsDepth = false;
		bool exportsSampleMask = false;
	};
	/** @brief a_module's facts. A module that does not parse as SPIR-V is not known. */
	FragmentFacts FragmentFactsOf(std::span<const std::byte> a_module);

	/** @brief A content hash of a stage's module, as pipelines.csv and stages.csv name it. */
	std::uint64_t ModuleHash(std::span<const std::byte> a_module);

	/** @brief How a stage was compiled: enough to compile it again outside the game. */
	struct StageNote
	{
		std::string source;   // the shader file
		std::string target;   // the profile, such as ps_6_6
		std::string defines;  // every define, as DXC's -D arguments
	};
	/** @brief Keeps a compiled stage's note under its module's hash. Any thread. */
	void NoteStage(std::span<const std::byte> a_module, StageNote a_note);

	/** @brief A created pipeline: its name, stages and the state that decides when depth is tested. */
	struct PipelineNote
	{
		std::string name;
		std::uint64_t handle = 0;  // (index << 32) | generation, 0 when creation failed
		std::span<const std::byte> vertex, pixel;
		bool depthEnable = false;
		bool depthWrite = false;
		bool stencilWrite = false;
		std::uint32_t depthFunc = 0;  // rhi::CompareOp
		bool alphaToCoverage = false;
		std::uint32_t targets = 0;
	};
	/**
	 * @brief Keeps a pipeline and checks its fragment stage against its depth state. Early tests are safe when the pipeline
	 * writes no depth or stencil, or when the stage drops no fragment and exports no depth. A stage that stores to memory without
	 * them where they are safe makes the GPU test depth after shading, so it shades every occluded fragment. A stage with early
	 * tests in a pipeline that writes depth writes it for fragments it then drops. Each of these is logged once per stage. A stage
	 * without early tests where they are safe is only listed (an advisory): whether the driver then tests late depends on whether
	 * it treats the stage as writing memory. Any thread.
	 */
	void NotePipeline(const PipelineNote& a_note);

	/** @brief A created pipeline's name, or empty for one the census does not hold. Any thread. */
	std::string NameOf(std::uint64_t a_handle);

	/** @brief The pipelines created this session, one row each, with the checks' findings. */
	std::string PipelinesCsv();
	/** @brief The stages compiled this session, one row each, with what compiles them again. */
	std::string StagesCsv();
	/** @brief Pipelines with a logged finding this session. */
	std::uint32_t Findings();
	/** @brief Pipelines with an advisory this session. */
	std::uint32_t Advisories();
}
