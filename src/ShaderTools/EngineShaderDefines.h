#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace SIE
{
	enum class ShaderClass
	{
		Vertex,
		Pixel,
		Compute,
		Total,
	};

	/** @brief The defines a shader of a_type is compiled with for the engine's a_descriptor. None but the common ones for an ImageSpace shader. */
	std::vector<std::pair<std::string, std::string>> GetCompileDefines(RE::BSShader::Type a_type, ShaderClass a_class, std::uint32_t a_descriptor);
}
