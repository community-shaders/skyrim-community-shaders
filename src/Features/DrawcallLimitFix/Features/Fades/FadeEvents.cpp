// Engine events that change fade roots: placement snaps and fadeAmount writes. Each feeds a key-only engine channel.

#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"

#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"  // kFadeStatics, kFadeState
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/NodeCaptures.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace DCLF::Features::Fades
{
	namespace
	{
		/**
		 * @brief Placement snaps. FUN_14147aa20, called from the cell attach, sets a fade node's fade, snap radius and last visible frame.
		 * A root listed before its snap must be reseeded from the node.
		 */
		// No wake needed, because the snap's cell attach already wakes the pass.
		RenderGraph::Frame::EventQueue<const void*> fadeSnapEvents;

		/**
		 * @brief Actor::SetAlpha (vfunc 0xE1) writes the actor root's fadeAmount at +0x100 every frame of an actor fade-in.
		 * Without these events an actor listed mid-fade would keep that alpha.
		 */
		// No wake needed, because a fade writes every frame and the next pass takes them.
		RenderGraph::Frame::EventQueue<const void*> fadeAmountEvents;

		// Rare. About one per newly seeded actor root.
		std::mutex recheckMutex;
		std::vector<const void*> rechecked;
		std::atomic<std::uint32_t> recheckPending{ 0 };

		// The roots DCLF writes whose fade was stored straight. The update that stores them runs on the simulation lane, before the
		// main thread's next step begins with the write-back.
		RenderGraph::Frame::EventQueue<const void*> storedFadeEvents;
		// Main thread only: the generation seeded since, 0 for none yet. An entry goes with the first report of that state.
		ankerl::unordered_dense::map<const void*, std::uint32_t> storedFades;

		void TakeStoredFades()
		{
			storedFadeEvents.Drain([](const void* a_node) { storedFades.insert_or_assign(a_node, 0u); });
		}

		/**
		 * @brief A fade stored straight on the node and reported (NotifyWritten). The GPU's state would step on from its own value, so
		 * the root is seeded from the node again, as after a placement snap.
		 */
		void OnFadeWritten(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& written = *reinterpret_cast<const SWF_WrittenEvent*>(a_event);
			// A material is no NiObject, and is reported without this field.
			if (!written.object || !(written.fields & SWF_FIELD_FADE))
				return;
			auto* object = netimmerse_cast<RE::NiAVObject*>(static_cast<RE::NiObject*>(written.object));  // lifetime-ok: the writer reports it while it holds it
			auto* node = object ? object->AsFadeNode() : nullptr;
			if (!node)
				return;
			if (FadeWrittenByDclf(node))
				storedFadeEvents.Push(node);
			ChangeOrder::Push([&] { Extensions::PushNodeUpdate(node, Scene::kFadeStatics | Scene::kFadeState | Api::kNodeFieldFadeAmount); }, [&] { fadeSnapEvents.Push(node); });
			Extensions::WakeChannel(Scene::FadeSnapsChannelId());
		}

		// The cell attach writes the fade statics before calling the snap, so this update carries them too.
		void OnFadeSnap(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0)) {
				ChangeOrder::Push(
					[&] {
						if (netimmerse_cast<RE::BSFadeNode*>(node))
							Extensions::PushNodeUpdate(node, Scene::kFadeStatics | Scene::kFadeState);
					},
					[&] { fadeSnapEvents.Push(node); });
			}
		}

		std::size_t DrainFadeSnaps(Api::KeySink& a_sink)
		{
			return fadeSnapEvents.Drain(a_sink);
		}

		std::size_t DrainFadeAmounts(Api::KeySink& a_sink)
		{
			return fadeAmountEvents.Drain(a_sink);
		}

		void PushFadeAmount(const void* a_key)
		{
			auto* root = static_cast<RE::NiAVObject*>(const_cast<void*>(a_key));
			ChangeOrder::Push(
				[&] {
					if (root->AsFadeNode())
						Extensions::PushNodeUpdate(root, Api::kNodeFieldFadeAmount);
				},
				[&] { fadeAmountEvents.Push(a_key); });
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
		if (a_node && a_node->AsFadeNode()) {
			{
				std::lock_guard lock(recheckMutex);
				// Bounded, because a node whose event never reaches a listed root is never taken.
				if (rechecked.size() >= 1024)
					rechecked.erase(rechecked.begin());
				rechecked.push_back(a_node);
				recheckPending.store(static_cast<std::uint32_t>(rechecked.size()), std::memory_order_release);
			}
			PushFadeAmount(a_node);
		}
	}

	bool TakeRecheck(const void* a_node)
	{
		if (recheckPending.load(std::memory_order_acquire) == 0)
			return false;
		std::lock_guard lock(recheckMutex);
		const auto it = std::find(rechecked.begin(), rechecked.end(), a_node);
		if (it == rechecked.end())
			return false;
		rechecked.erase(it);
		recheckPending.store(static_cast<std::uint32_t>(rechecked.size()), std::memory_order_release);
		return true;
	}

	void RegisterEngine(Api::InstallContext& a_context, Api::EngineChannelId& a_snaps, Api::EngineChannelId& a_amounts)
	{
		// Snaps register first so they apply before amounts.
		a_snaps = a_context.RegisterEngineChannel({ .name = "fade snaps",
			.kind = Api::ChannelKind::Keys,
			.apply = Api::ChannelApply::BeforeStructural,
			.drain = &DrainFadeSnaps });
		a_amounts = a_context.RegisterEngineChannel({ .name = "fade amounts",
			.kind = Api::ChannelKind::Keys,
			.apply = Api::ChannelApply::BeforeStructural,
			.drain = &DrainFadeAmounts,
			.push = &PushFadeAmount });
	}

	void InstallEarlyHooks()
	{
		// The entry ownership will not install without NoteRootStatesInstalled.
		SceneWriter::FollowCall(SWF_HOOK_FADE_SNAP, &OnFadeSnap, SWF_PHASE_POST);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, &OnFadeWritten);
		Extensions::NoteRootStatesInstalled();
	}
}
