// The particle shader port's program family, built from Particle.hlsl's DCLF build.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		inline constexpr Engine::Offset kParticleShader{ { 415316 }, { 528370 } };  // BSParticleShader*

		/** @brief Null before the shader exists or when the global is not a Particle shader. Safe from any thread. */
		const void* ParticleShader()
		{
			static const REL::Relocation<RE::BSShader**> instance{ REL::Offset(kParticleShader) };
			auto* shader = *instance.get();
			return shader && shader->shaderType.get() == RE::BSShader::Type::Particle ? shader : nullptr;
		}
	}

	void RegisterPrograms(Api::InstallContext& a_context)
	{
		// Must register after the port. The vertex and pixel stages read everything per frame from the palette block's header, so the
		// family packs no technique or PerGeometry rows.
		a_context.RegisterProgramFamily({
			.family = Api::ProgramFamily::ParticleShader,
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Particle),
			.name = "Particle",
			.keyName = "particle-shader",
			.sourcePath = "Data/Shaders/Particle.hlsl",
			.nativeNote = "particle shader glows stay with the precipitation client",
			.stages = Api::ProgramStages::VertexPixel,
			.build = Api::ProgramBuild::ForwardOrDecal,
			.rowBlocks = false,
			.rootViewsForwardOnly = true,
			.programSource = &ParticleShader,
		});
	}
}
