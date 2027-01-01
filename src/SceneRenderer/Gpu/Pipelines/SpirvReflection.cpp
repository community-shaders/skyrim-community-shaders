#include "SceneRenderer/Gpu/Pipelines/SpirvReflection.h"

#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"

namespace SceneRenderer
{
	bool SpirvReflection::Parse(std::span<const std::byte> a_module)
	{
		// DXIL keeps its HLSL registers, shifted here as the SPIR-V builds shift them. The pass's push block is push data; the draw's
		// (kDrawPushBinding) is kept for the checks.
		org::services::DxilBindingLayout layout;
		layout.constantBufferShift = kBindingShiftB;
		layout.textureShift = kBindingShiftT;
		layout.samplerShift = kBindingShiftS;
		layout.unorderedShift = kBindingShiftU;
		layout.pushConstantRegister = kFramePushBinding;
		if (!ShaderReflection::Parse(a_module, layout))
			return false;
		// A stage's reflection is kept, and the shared blocks have hundreds of members no build looks at.
		std::erase_if(blockMembers, [](const BlockMember& a_member) { return a_member.block != "PerTechnique" && a_member.block != "PerMaterial" && a_member.block != "PerGeometry"; });
		blockMembers.shrink_to_fit();
		inputs = {};
		stageInputs = {};
		stageOutputs = {};
		constantBuffers = {};
		return true;
	}
}
