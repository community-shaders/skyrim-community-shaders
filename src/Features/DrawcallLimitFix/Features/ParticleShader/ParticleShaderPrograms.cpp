#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		inline constexpr Engine::Offset kParticleShader{ { 415316 }, { 528370 } };  // BSParticleShader*

		/** @brief Null before the shader exists. Any thread. */
		const void* ParticleShader()
		{
			static const REL::Relocation<RE::BSShader**> instance{ REL::Offset(kParticleShader) };
			auto* shader = *instance.get();
			return shader && shader->shaderType.get() == RE::BSShader::Type::Particle ? shader : nullptr;
		}
	}

	void RegisterPrograms(Api::InstallContext& a_context)
	{
		// After the port. The stages read everything per frame from the palette block's header.
		a_context.RegisterProgramFamily({
			.family = Api::ProgramFamily::ParticleShader,
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Particle),
			.name = "Particle",
			.keyName = "particle-shader",
			.sourcePath = "Data/Shaders/Particle.hlsl",
			.build = Api::ProgramBuild::ForwardOrDecal,
			.rootViewsForwardOnly = true,
			.programSource = &ParticleShader,
		});
	}
}
