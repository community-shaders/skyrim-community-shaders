#pragma once

#include <ORGModuleServices/ShaderCompiler.h>

#include <filesystem>
#include <vector>

namespace Util::CompiledShaders
{
	/**
	 * What a player's game had to compile although the package ships compiled shaders. Each such shader is named in the log and in
	 * compiled-shaders.txt beside the shader store. The file keeps what earlier sessions compiled, since a second start reads those
	 * shaders from the disk cache. A diagnostic capture takes it along, and tools/collect-shader-variants.py reads it.
	 */

	/** @brief Setup: the shader compiler's inspector, which then calls a_next. Lists nothing when the package ships no shaders. Opens the shader store. */
	org::services::ShaderCompiler::Inspector Inspect(org::services::ShaderCompiler::Inspector a_next);

	/** @brief The lists of variants this player's game used: its compiled shaders, pipelines and engine draw programs. Any thread. */
	std::vector<std::filesystem::path> VariantLists();
}
