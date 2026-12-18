#pragma once

#include <ORGModuleServices/ShaderReflection.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

/// Places a SPIR-V module's stage variables where FXC would, so DXVK's input layouts and signatures line up. The variables come
/// from OMS's reflection (ShaderReflection::stageInputs and stageOutputs).
namespace Util::Spirv
{
	constexpr uint32_t kNoLocation = org::services::ShaderReflection::kNoLocation;
	using ComponentType = org::services::ShaderReflection::ComponentType;
	using IoVariable = org::services::ShaderReflection::StageVariable;

	/** @brief A stage's place for one variable: FXC's register and first component. */
	struct IoPlacement
	{
		uint32_t reg = 0;  ///< kNoLocation for what has no register, like SV_Depth.
		uint32_t component = 0;
	};

	/**
	 * @brief What FXC assigns to each variable, in a_variables' order. tools/shader-compare/dxc_survey.py checks this rule against FXC's output.
	 *
	 * In declaration order, a variable goes in the first earlier register that it fits and that interpolates the same. Arrays and matrices start
	 * their own registers, and so do system values, which take a whole one. SV_Target is numbered by its index. Vertex inputs are not packed.
	 */
	std::vector<IoPlacement> PlaceLikeFxc(std::span<const IoVariable> a_variables, bool a_packs);

	/**
	 * @brief Moves a module's stage variables to the given registers.
	 * @param a_module The optimized module, whose variables keep the numbering they have in a_interface.
	 * @param a_interface The reflection of the build that keeps every stage variable: its stageInputs and stageOutputs.
	 * @return The module with its Location and Component decorations rewritten.
	 */
	std::vector<uint32_t> PlaceVariables(std::span<const uint32_t> a_module, const org::services::ShaderReflection& a_interface, std::span<const IoPlacement> a_inputs,
		std::span<const IoPlacement> a_outputs);
}
