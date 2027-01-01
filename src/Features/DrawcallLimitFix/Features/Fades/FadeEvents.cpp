#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"

#include "Features/DrawcallLimitFix/Features/Fades/FadeNodeFields.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/Fades.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"  // kFadeStatics, kFadeState
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/NodeCaptures.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "Snapshot/EngineReads.h"

#include <ankerl/unordered_dense.h>
#include <cstdint>
#include <cstring>

namespace DCLF::Features::Fades
{
	namespace
	{
		/**
		 * @brief AE 105493, called from the cell attach, sets a node's fade, snap radius and last visible frame, so its root is seeded again. The
		 * attach already wakes the pass.
		 */
		RenderGraph::Frame::EventQueue<const void*> fadeSnapEvents;

		/** @brief Actor::SetAlpha (vfunc 0xE1) writes the actor root's fadeAmount every frame of a fade-in, so the next pass takes them without a wake. */
		RenderGraph::Frame::EventQueue<const void*> fadeAmountEvents;

		// Nodes whose fade was stored straight, by a reported write or a snap. The simulation lane pushes them before the main thread's next
		// step begins with the write-back.
		RenderGraph::Frame::EventQueue<const void*> storedFadeEvents;
		// Main thread. The generation seeded since, or 0. An entry goes with that state's first report.
		ankerl::unordered_dense::map<const void*, std::uint32_t> storedFades;

		void TakeStoredFades()
		{
			// Not at the store: nothing may keep the writer tables for its thread.
			storedFadeEvents.Drain([](const void* a_node) {
				if (FadeWrittenByDclf(a_node))
					storedFades.insert_or_assign(a_node, 0u);
			});
		}

		/**
		 * @brief A fade stored on the node and reported (NotifyWritten). The root is seeded from the node again, or its state would step on from its
		 * own value.
		 */
		void OnFadeWritten(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& written = *reinterpret_cast<const SWF_WrittenEvent*>(a_event);
			// A material is no NiObject, and comes without this field.
			if (!written.object || !(written.fields & SWF_FIELD_FADE))
				return;
			auto* object = netimmerse_cast<RE::NiAVObject*>(static_cast<RE::NiObject*>(written.object));  // lifetime-ok: the writer reports it while it holds it
			auto* node = object ? object->AsFadeNode() : nullptr;
			if (!node)
				return;
			storedFadeEvents.Push(node);
			ChangeOrder::Push([&] { Extensions::PushNodeUpdate(node, Scene::kFadeStatics | Scene::kFadeState | Api::kNodeFieldFadeAmount); }, [&] { fadeSnapEvents.Push(node); });
		}

		// The attach writes the fade statics before the snap, so this update carries them too.
		void OnFadeSnap(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0)) {
				// A report from before the snap may still be on its way to the node.
				storedFadeEvents.Push(node);
				ChangeOrder::Push(
					[&] {
						if (netimmerse_cast<RE::BSFadeNode*>(node))
							Extensions::PushNodeUpdate(node, Scene::kFadeStatics | Scene::kFadeState);
					},
					[&] { fadeSnapEvents.Push(node); });
			}
		}

		/** @brief Any thread, lock-free, after a store to a 3D root's fadeAmount or LOD type. The next pass takes it, without a wake. */
		void PushFadeAmount(RE::NiAVObject* a_root)
		{
			ChangeOrder::Push(
				[&] {
					if (a_root->AsFadeNode())
						Extensions::PushNodeUpdate(a_root, Api::kNodeFieldFadeAmount | SceneCapture::NodeRecord::kFadeType);
				},
				[&] { fadeAmountEvents.Push(a_root); });
		}

		/** @brief Actor::SetAlpha (vfunc 0xE1, AE 38722) writes fadeAmount on the 3D root and the first-person root. */
		void OnSetAlpha(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			// PRE saves both roots in scratch[0..1] and their fadeAmount in scratch[2..3].
			if (SceneWriter::IsPre(a_event)) {
				auto* actor = SceneWriter::Arg<RE::Actor*>(a_event, 0);
				RE::NiAVObject* roots[2]{ actor->Get3D1(false), actor->Get3D1(true) };
				for (std::uint32_t i = 0; i < 2; ++i) {
					const float before = roots[i] ? SceneRenderer::Engine::At<float>(roots[i], FadeNodeField::kFadeAmount) : 0.0f;
					a_scratch[i] = reinterpret_cast<std::uintptr_t>(roots[i]);
					std::memcpy(&a_scratch[2 + i], &before, sizeof(before));
				}
				return;
			}
			for (std::uint32_t i = 0; i < 2; ++i) {
				auto* root = reinterpret_cast<RE::NiAVObject*>(a_scratch[i]);  // lifetime-ok: the actor holds it across its own call
				float before;
				std::memcpy(&before, &a_scratch[2 + i], sizeof(before));
				if (root && SceneRenderer::Engine::At<float>(root, FadeNodeField::kFadeAmount) != before && (i == 0 || a_scratch[1] != a_scratch[0]))
					PushFadeAmount(root);
			}
		}

		/**
		 * @brief A LOD type stored on a placed node. A disable with a fade sets type 9, which is past any fade distance, and the engine removes the
		 * 3D once currentFade reaches 0.
		 */
		void NoteFadeType(RE::NiAVObject* a_node)
		{
			if (a_node)
				PushFadeAmount(a_node);
		}

		void OnFadeLodType(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			NoteFadeType(SceneWriter::Arg<RE::NiAVObject*>(a_event, 0));
		}

		/** @brief Disable and Enable, by Papyrus and the console, store the type inline. a_argument is the reference's place in the call. */
		template <std::uint32_t a_argument>
		void OnReferenceFade(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* reference = SceneWriter::Arg<RE::TESObjectREFR*>(a_event, a_argument))
				NoteFadeType(reference->Get3D());
		}
	}

	bool FadeStoredSince(const void* a_node, std::uint32_t a_generation)
	{
		TakeStoredFades();
		const auto it = storedFades.find(a_node);
		if (it == storedFades.end())
			return false;
		if (it->second == 0 || a_generation < it->second)
			return true;
		storedFades.erase(it);
		return false;
	}

	void NoteFadeSeeded(const void* a_node, std::uint32_t a_generation)
	{
		TakeStoredFades();
		if (const auto it = storedFades.find(a_node); it != storedFades.end())
			it->second = a_generation;
	}

	void RecheckFadeAmount(RE::NiAVObject* a_node)
	{
		if (a_node && a_node->AsFadeNode())
			PushFadeAmount(a_node);
	}

	void RecheckPlayerFades()
	{
		struct Seen
		{
			const void* root = nullptr;  // an identity: a new root is sent whatever its amount
			float amount = 0.0f;
			bool operator==(const Seen&) const = default;
		};
		static Seen seen[2];
		auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
		for (const bool firstPerson : { false, true }) {
			auto* root = player ? player->Get3D(firstPerson) : nullptr;
			auto* node = root ? root->AsFadeNode() : nullptr;
			const Seen now{ node, node ? SceneRenderer::Engine::At<float>(node, FadeNodeField::kFadeAmount) : 0.0f };
			if (now == seen[firstPerson])
				continue;
			seen[firstPerson] = now;
			if (!node)
				continue;
			PushFadeAmount(node);
		}
	}

	void RegisterEngine(Api::InstallContext& a_context, Api::EngineChannelId& a_snaps, Api::EngineChannelId& a_amounts)
	{
		// Snaps apply before amounts.
		a_snaps = a_context.RegisterEngineChannel({ .name = "fade snaps",
			.drain = [](Api::KeySink& a_sink) -> std::size_t { return fadeSnapEvents.Drain(a_sink); } });
		a_amounts = a_context.RegisterEngineChannel({ .name = "fade amounts",
			.drain = [](Api::KeySink& a_sink) -> std::size_t { return fadeAmountEvents.Drain(a_sink); } });
	}

	void InstallEarlyHooks()
	{
		// InstallUpdateEntry fails without NoteRootStatesInstalled.
		SceneWriter::FollowCall(SWF_HOOK_FADE_SNAP, &OnFadeSnap, SWF_PHASE_POST);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, &OnFadeWritten);
		SceneWriter::FollowCall(SWF_HOOK_ACTOR_SET_ALPHA, &OnSetAlpha);
		SceneWriter::FollowCall(SWF_HOOK_FADE_SET_LOD_TYPE, &OnFadeLodType, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_REFERENCE_DISABLE, &OnReferenceFade<0>, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_REFERENCE_ENABLE, &OnReferenceFade<0>, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_DISABLE_COMMAND, &OnReferenceFade<2>, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_ENABLE_COMMAND, &OnReferenceFade<2>, SWF_PHASE_POST);
		Extensions::NoteRootStatesInstalled();
	}
}
