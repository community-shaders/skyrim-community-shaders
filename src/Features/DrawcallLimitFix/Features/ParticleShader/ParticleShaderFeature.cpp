// Particle shader geometry: the object class and the root its geometry hangs under.
//
// Every TESEffectShader's particle shader geometry hangs under one NiNode (TESEffectShader AE 17325 attaches it there), which the
// shared particles job updates (AE 17341). Its pointer is a global (AE 400800, SE 514640). The job detaches a dead geometry
// through the root's DetachChildAt (vtable +0x1D0), so the scene tracker sees it.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/EngineReads.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <atomic>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr Engine::Offset kParticleShaderRoot{ { 400800 }, { 514640 } };

		std::atomic<const void*> listedRoot{ nullptr };

		/** @brief Game thread, every update and at each category capture. One read. */
		RE::NiNode* EffectParticleRoot()
		{
			auto* root = CS_ENGINE_READ(Scene, CapturePoint, Engine::Global<RE::NiNode*>(kParticleShaderRoot));
			listedRoot.store(root, std::memory_order_relaxed);
			return root;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::ParticleShader, .categoryRoot = &EffectParticleRoot });
			RegisterPort(a_context);
			RegisterPrograms(a_context);
			Snapshots::Get().Install(a_context);
			RegisterRows(a_context);
			RegisterCensus(a_context);
			logger::info("[DCLF] particle shader: on: the shader effects' particle root is tracked");
		}
	}

	const void* ListedRoot()
	{
		return listedRoot.load(std::memory_order_relaxed);
	}

	Api::Feature Feature()
	{
		return { .name = "particle-shader", .install = &Install };
	}
}
