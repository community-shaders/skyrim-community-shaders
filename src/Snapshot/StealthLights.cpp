#include "Snapshot/StealthLights.h"

#include "EnginePorts/CodeCheck.h"

#include <cstdint>
#include <utility>

namespace Snapshot::StealthLights
{
	namespace
	{
		// The attach walk skips a light whose NiLight fade is at or below this (AE 187053: 0.05).
		constexpr float kAttachMinFade = 0.05f;

		/** @brief BSLight's luminance at a point (SE 101303, AE 108292); 0 for the excluded NiLight. */
		float Luminance(RE::BSLight* a_light, const RE::NiPoint3* a_point, RE::NiLight* a_exclude)
		{
			using func_t = float (*)(RE::BSLight*, const RE::NiPoint3*, RE::NiLight*);
			static REL::Relocation<func_t> func{ REL::RelocationID(101303, 108292) };
			return func(a_light, a_point, a_exclude);
		}

		thread_local RE::Actor* t_actor = nullptr;

		/** @brief CalculateLightValue's LOS location call (SE 38900, AE 39946), the one place the actor is in hand before the NPC sum. */
		struct LosLocation
		{
			static RE::NiPoint3* thunk(RE::Actor* a_actor, RE::NiPoint3* a_out, std::uint32_t a_location)
			{
				t_actor = a_actor;
				return func(a_actor, a_out, a_location);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		RE::BSGeometry* SkinGeometry(RE::Actor* a_actor, const RE::BSShaderProperty* a_property)
		{
			auto* root = a_actor ? a_actor->Get3D(false) : nullptr;
			RE::BSGeometry* found = nullptr;
			if (root)
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
					if (a_geometry->GetGeometryRuntimeData().shaderProperty.get() != a_property)
						return RE::BSVisit::BSVisitControl::kContinue;
					found = a_geometry;
					return RE::BSVisit::BSVisitControl::kStop;
				});
			return found;
		}

		/** @brief Whether the attach walk would give the light to geometry with this bound. */
		bool Reaches(RE::BSLight* a_light, const RE::NiBound& a_bound)
		{
			const auto* niLight = a_light->light.get();
			if (!niLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return false;
			const auto& data = niLight->GetLightRuntimeData();
			if (data.fade <= kAttachMinFade)
				return false;
			const auto d = niLight->world.translate - a_bound.center;
			const float reach = data.radius.x + a_bound.radius;
			return d.x * d.x + d.y * d.y + d.z * d.z <= reach * reach;
		}

		/**
		 * @brief The NPC sum (SE 100989, AE 107776) over the active lights the attach walk would assign (no portal test). Shadow lights are never in
		 * geometry light lists.
		 */
		struct NpcSum
		{
			static float thunk([[maybe_unused]] RE::BSShaderPropertyLightData* a_list, const RE::NiPoint3* a_point, RE::NiLight* a_exclude,
				[[maybe_unused]] std::uint32_t a_first)
			{
				auto* node = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				auto* actor = std::exchange(t_actor, nullptr);
				auto* process = actor ? actor->GetMiddleHighProcess() : nullptr;
				auto* geometry = process ? SkinGeometry(actor, process->lightingProperty.get()) : nullptr;
				if (!node || !geometry)
					return 0.0f;
				auto& data = node->GetRuntimeData();
				float sum = 0.0f;
				RE::BSSpinLockGuard guard(data.lightQueueLock);
				for (const auto& light : data.activeLights)
					if (light && Reaches(light.get(), geometry->worldBound))
						sum += Luminance(light.get(), a_point, a_exclude);
				return sum;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallHooks()
	{
		const auto calculate = REL::RelocationID(38900, 39946).address();
		const auto los = calculate + 0x123;
		const auto npc = calculate + REL::Relocate(0x247, 0x25C);
		RenderGraph::Engine::CodeCheck::RequireChainedCall("stealth lights", "CalculateLightValue's LOS location call", los, REL::RelocationID(36755, 37771).address());
		RenderGraph::Engine::CodeCheck::RequireSkippingCall("stealth lights", "CalculateLightValue's NPC light sum", npc, REL::RelocationID(100989, 107776).address(),
			"while CS draws the game", "does not run there");
		stl::write_thunk_call<LosLocation>(los);
		stl::write_thunk_call<NpcSum>(npc);
		logger::info("[Snapshot] stealth light level: NPCs' light sums walk the world's active lights");
	}
}
