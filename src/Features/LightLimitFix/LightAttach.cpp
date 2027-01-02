#include "Features/LightLimitFix/LightAttach.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LightAttachGate.h"
#include "Globals.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>
#include <cstring>
#include <mutex>

namespace LightAttach
{
	namespace
	{
		// The per-frame dynamic light call: inlined in ShadowSceneNode::ProcessQueuedLights on AE (same offset on 1.6 and 1.7).
		constexpr std::uintptr_t kDynamicEnableCallOffset = 0x6E2;
		// On SE 1.5.97 the same call sits in ShadowSceneNode::PurgeStaleLights.
		constexpr std::uintptr_t kSePurgeEnableCallRva = 0x12BE843;
		// Longest run of frames an unchanged light skips its walk. A longer one saves hardly any more.
		constexpr std::uint32_t kRefreshFrames = 60;

		std::mutex trackerLock;
		LightAttachGate::Tracker tracker;
		[[maybe_unused]] const bool g_lightAttachHolders = ::Snapshot::Holders::Register({ .name = "LightLimitFix.LightAttachGate", .bound = ::Snapshot::Holders::Bound::Process, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																							  std::lock_guard lock(trackerLock);
																							  return ::Snapshot::Holders::Count{ .items = tracker.Size() };
																						  },
			.limit = "at most 8192 entries",
			.maxItems = 8192,
			.holds = "a light's attach state, keyed by its pointer (no reference)" });
		std::atomic<bool> tracking{ false };
		std::atomic<bool> installed{ false };
		std::uintptr_t plainLightVtable = 0;

		/**
		 * @brief What the attach walk reads from the light and its scene node.
		 *
		 * The walk also reads the receivers: it takes only those drawn last frame (kAccumulated) or kAlwaysDraw that the light's
		 * bound reaches. The signature leaves them out, so a skipped walk keeps the last walk's until the refresh. That changes no
		 * shading in the world, where no shader reads a pass's point lights, and the menu scene is never skipped.
		 */
		LightAttachGate::Signature MakeSignature(RE::ShadowSceneNode& a_node, RE::BSLight& a_light)
		{
			LightAttachGate::Signature signature{};
			std::size_t next = 0;
			const auto append = [&](const auto& a_value) {
				static_assert(sizeof(a_value) % sizeof(std::uint32_t) == 0);
				std::memcpy(&signature[next], &a_value, sizeof(a_value));
				next += sizeof(a_value) / sizeof(std::uint32_t);
			};

			RE::NiLight* niLight = a_light.light.get();
			append(niLight);
			if (niLight) {
				const auto& runtime = niLight->GetLightRuntimeData();
				append(niLight->world.translate);
				append(runtime.radius);
				append(runtime.fade);
				append(niLight->GetFlags());
			}
			append(a_light.worldTranslate);
			append(a_light.portalGraph);
			append(a_node.GetRuntimeData().portalGraph);
			return signature;
		}

		struct DynamicLightEnable
		{
			static void thunk(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				auto& feature = globals::features::lightLimitFix;
				// Cell loads reuse light addresses, so tracking restarts after every loading screen.
				if (!feature.loaded || !feature.settings.SkipRedundantLightAttach || globals::state->isLoadingMenuOpen) {
					if (tracking.exchange(false)) {
						std::lock_guard lock(trackerLock);
						tracker.Clear();
					}
					func(a_node, a_light);
					return;
				}

				// Menu 3D (inventory, books, lockpicking) runs through shadowSceneNode[1], where LLF reads per-geometry light lists.
				if (a_node != CS_ENGINE_READ(ShaderManagerState, globals::game::smState)->shadowSceneNode[0]) {
					func(a_node, a_light);
					return;
				}

				// Gates plain BSLights only. A vtable read, not virtual IsShadowLight(): a chained crash-fix guard may yet skip a freed light.
				if (!a_light || *reinterpret_cast<const std::uintptr_t*>(a_light) != plainLightVtable) {
					if (a_light) {
						std::lock_guard lock(trackerLock);
						tracker.Forget(a_light);
					}
					func(a_node, a_light);
					return;
				}

				tracking = true;
				bool walk;
				{
					const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
					const auto before = MakeSignature(*a_node, *a_light);
					std::lock_guard lock(trackerLock);
					walk = tracker.ShouldWalk(a_light, before, frame, kRefreshFrames);
				}
				if (!walk) {
					return;
				}

				func(a_node, a_light);
				const auto after = MakeSignature(*a_node, *a_light);
				std::lock_guard lock(trackerLock);
				tracker.RecordWalk(a_light, after);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool IsSupported()
	{
		return installed.load(std::memory_order_relaxed);
	}

	void Install()
	{
		const auto callSite = REL::Module::IsAE() ?
		                          REL::RelocationID(99701, 106335).address() + kDynamicEnableCallOffset :
		                          REL::Offset(kSePurgeEnableCallRva).address();
		// Another plugin's hook here (e.g. Shadow Scene Node Crash Fix) is kept as the next link, so its guard still runs on walks.
		const bool hooked = Util::VersionedRelocation::IsCallHookedByPlugin(callSite);
		if (!hooked && !Util::VersionedRelocation::IsCallTo(callSite, REL::RelocationID(99708, 106342).address())) {
			logger::warn("[LLF] Light attach gate not applied: unexpected code at the per-frame light enable (unverified runtime)");
			return;
		}
		plainLightVtable = RE::VTABLE_BSLight[0].address();
		stl::write_thunk_call<DynamicLightEnable>(callSite);
		installed = true;
		logger::info("[LLF] Installed light attach gate{}", hooked ? ", chained onto another plugin's hook" : "");
	}
}
