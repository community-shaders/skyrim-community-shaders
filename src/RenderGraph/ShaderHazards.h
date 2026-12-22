#pragma once

namespace org::services
{
	class ShaderCompiler;
}

namespace RenderGraph
{
	/**
	 * @brief Development builds: checks every SPIR-V module of a_compiler for code that is risky for a GPU driver's compiler
	 * (tools/shader-check). An error is fatal and names the shader, its entry point and the line. A warning is logged.
	 *
	 * Runs on the thread of each compile, before the module is used, for modules from the shader store too. The store folder remembers
	 * the modules without findings, so later starts only hash them. Only in builds with CS_SHADER_DEBUG_BUILD: other builds neither
	 * compile this nor link the checker.
	 * Setup: call before a_compiler is shared with other threads.
	 */
	void InstallShaderHazardCheck(org::services::ShaderCompiler& a_compiler);
}
