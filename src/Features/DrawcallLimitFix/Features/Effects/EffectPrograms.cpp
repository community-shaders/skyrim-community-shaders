#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Effects
{
	namespace
	{
		/** @brief Null before the shader exists. Any thread. */
		const void* EffectShader()
		{
			static const REL::Relocation<RE::BSShader**> instance{ REL::Offset(Address::kEffectShader) };
			auto* shader = *instance.get();
			return shader && shader->shaderType.get() == RE::BSShader::Type::Effect ? shader : nullptr;
		}
	}

	void RegisterPrograms(Api::InstallContext& a_context)
	{
		// After the port. A first-person view draws effects forward only.
		a_context.RegisterProgramFamily({
			.family = Api::ProgramFamily::Effect,
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Effect),
			.name = "Effect",
			.keyName = "effect",
			.sourcePath = "Data/Shaders/Effect.hlsl",
			.build = Api::ProgramBuild::ForwardOrDecal,
			.rootViewsForwardOnly = true,
			.records = { .suppressEmittance = kRecordEffectSuppressEmittance,
				.alphaRefPassBits = EffectFlag::Blood,
				.untestedAlphaRef = kRecordEffectUntestedAlphaRef },
			.programSource = &EffectShader,
		});
	}
}
