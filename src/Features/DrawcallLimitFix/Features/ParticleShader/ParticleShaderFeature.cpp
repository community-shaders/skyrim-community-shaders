// Every TESEffectShader's particle shader geometry hangs under one NiNode (AE 17325 attaches it there), which the shared particles job updates
// (AE 17341). The job detaches a dead geometry through the root's DetachChildAt (vtable +0x1D0), so the scene tracker sees it.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/EngineReads.h"

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr Engine::Offset kParticleShaderRoot{ { 400800 }, { 514640 } };

		/** @brief Game thread, every update and at each category capture. */
		RE::NiNode* EffectParticleRoot()
		{
			return CS_ENGINE_READ(Scene, Engine::Global<RE::NiNode*>(kParticleShaderRoot));
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterCategoryRoots({ .root = &EffectParticleRoot });
			RegisterPort(a_context);
			RegisterPrograms(a_context);
			Snapshots::Install();
			RegisterRows(a_context);
			logger::info("[DCLF] particle shader: on: the shader effects' particle root is tracked");
		}
	}

	Api::Feature Feature()
	{
		return { .name = "particle-shader", .install = &Install };
	}
}
