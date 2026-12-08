// Particle shader geometry: the switch, the object class and the root its geometry hangs under.
//
// Every TESEffectShader's particle shader geometry hangs under one NiNode (TESEffectShader AE 17325 attaches it there), which the
// shared particles job updates (AE 17341). Its pointer is a global (AE 400800, SE 514640). The job detaches a dead geometry
// through the root's DetachChildAt (vtable +0x1D0), so the scene tracker sees it.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Snapshot/EngineReads.h"

#include <atomic>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr Engine::Offset kParticleShaderRoot{ { 400800 }, { 514640 } };

		bool enabled = false;  // install
		std::atomic<const void*> listedRoot{ nullptr };

		/** @brief Render thread, every frame and at each category capture. One read. */
		RE::NiNode* EffectParticleRoot()
		{
			auto* root = CS_ENGINE_READ(Scene, RecordTime, Engine::Global<RE::NiNode*>(kParticleShaderRoot));
			listedRoot.store(root, std::memory_order_relaxed);
			return root;
		}

		void Install(Api::InstallContext& a_context)
		{
			const auto on = a_context.RegisterSwitch({ .name = "CS_DCLF_PARTICLE_SHADER", .kind = Api::SwitchKind::Feature, .reduced = Api::SwitchReduced::Zero,
				.description = "1 (default): shader effects' particle shader geometry (Detect Life, a fire hit's glow) are DCLF scene objects. "
							   "0: the precipitation family draws them" });
			enabled = SwitchValue(on) != "0";
			if (!enabled)
				return;
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::ParticleShader, .categoryRoot = &EffectParticleRoot });
			RegisterPort(a_context);
			RegisterPrograms(a_context);
			Snapshots::Get().Install(a_context);
			RegisterRows(a_context);
			RegisterCensus(a_context);
			logger::info("[DCLF] particle shader: on: the shader effects' particle root is tracked");
		}
	}

	bool Enabled()
	{
		return enabled;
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
