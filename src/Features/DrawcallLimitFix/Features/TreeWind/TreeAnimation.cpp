#include "Features/DrawcallLimitFix/Features/TreeWind/TreeAnimation.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeList.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWalk.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Snapshot/Holders.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/Retire.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <span>
#include <vector>

namespace DCLF::Features::TreeWind::TreeAnimation
{
	namespace
	{
		using namespace Engine;

		// AE 1.6.1170.
		constexpr std::size_t kAnimationList = 0x50;    // BSTArray<NiAVObject*> (a reference each, taken by hand)
		constexpr std::size_t kLock = 0x18;             // BSSpinLock (owner, count), the animation list's
		constexpr std::size_t kTreeLock = 0x10;         // BSSpinLock of the tree list
		constexpr std::size_t kMultiBound = 0x128;      // BSMultiBoundNode's BSMultiBound
		constexpr std::size_t kMultiBoundShape = 0x18;  // BSMultiBound's BSMultiBoundShape
		constexpr std::size_t kShapeResult = 0x10;      // the cull result the list loop (AE 27094) reads: 0 stale, 1 in, 2 out

		using List = RE::BSTArray<RE::NiAVObject*>;

		std::byte* Manager() { return Global<std::byte*>(TreeWind::Address::kTreeManager); }
		List& AnimationList(std::byte* a_manager) { return *reinterpret_cast<List*>(a_manager + kAnimationList); }
		RE::BSSpinLock& Lock(std::byte* a_manager, std::size_t a_offset = kLock) { return *reinterpret_cast<RE::BSSpinLock*>(a_manager + a_offset); }

		bool installed = false;
		ankerl::unordered_dense::set<const RE::NiAVObject*> owned;
		// Nodes DCLF took off the list, each holding the list's reference. Changed under the manager's lock from any thread. Never destroyed,
		// because nothing may release engine objects while the process is torn down.
		auto& detached = *new ankerl::unordered_dense::map<const RE::NiAVObject*, RE::NiAVObject*>();
		// Nodes the engine added, for the main thread to take off again if owned. Identity only.
		auto& added = *new RenderGraph::Frame::EventQueue<const RE::NiAVObject*>();
		std::atomic<std::uint32_t> held{ 0 };

		ankerl::unordered_dense::map<const RE::NiAVObject*, RE::NiPointer<RE::NiAVObject>> ownedTrees;
		// The fade roots as last followed, by root slot. Keys only.
		std::vector<const void*> followedRoots;
		bool running = false;
		struct WrittenResult
		{
			RE::NiPointer<RE::NiAVObject> tree;
			std::int32_t* result = nullptr;
			std::int32_t engine = 0;
		};
		std::vector<WrittenResult> written;

		// The hooks count on any thread, the rest on the main thread.
		std::atomic<std::uint64_t> engineAdds{ 0 }, engineRemoves{ 0 }, clears{ 0 };
		Counters stats;

		std::uint32_t TakeOff(List& a_list, const ankerl::unordered_dense::set<const RE::NiAVObject*>& a_take)
		{
			std::uint32_t kept = 0, taken = 0;
			const std::uint32_t size = a_list.size();
			for (std::uint32_t i = 0; i < size; ++i) {
				auto* node = a_list[i];
				if (node && a_take.contains(node) && detached.try_emplace(node, node).second) {
					++taken;
					continue;
				}
				a_list[kept++] = node;
			}
			if (kept != size)
				a_list.resize(kept);
			held.store(static_cast<std::uint32_t>(detached.size()), std::memory_order_relaxed);
			return taken;
		}

		struct Hooks
		{
			static void Add(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
				if (node) {
					added.Push(node);
					engineAdds.fetch_add(1, std::memory_order_relaxed);
				}
			}

			// The caller gets 0, as from the engine.
			static std::int32_t Remove(const SWF_EventHeader* a_event, void*)
			{
				auto* manager = SceneWriter::Arg<std::byte*>(a_event, 0);
				auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
				RE::NiAVObject* release = nullptr;
				if (node && manager) {
					auto& lock = Lock(manager);
					lock.Lock();
					if (const auto it = detached.find(node); it != detached.end()) {
						release = it->second;
						detached.erase(it);
						held.store(static_cast<std::uint32_t>(detached.size()), std::memory_order_relaxed);
					}
					lock.Unlock();
				}
				if (!release)
					return 0;
				engineRemoves.fetch_add(1, std::memory_order_relaxed);
				release->DecRefCount();
				return 1;
			}

			static void Clear(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
			{
				auto* manager = SceneWriter::Arg<std::byte*>(a_event, 0);
				std::vector<RE::NiAVObject*> release;
				if (manager) {
					auto& lock = Lock(manager);
					lock.Lock();
					for (const auto& [node, reference] : detached)
						release.push_back(reference);
					detached.clear();
					held.store(0, std::memory_order_relaxed);
					lock.Unlock();
				}
				for (auto* node : release)
					node->DecRefCount();
				clears.fetch_add(1, std::memory_order_relaxed);
			}
		};

		void DrainAdds(std::byte* a_manager)
		{
			ankerl::unordered_dense::set<const RE::NiAVObject*> take;
			added.Drain([&](const RE::NiAVObject* a_node) {
				if (owned.contains(a_node))
					take.insert(a_node);
			});
			if (take.empty() || !a_manager)
				return;
			auto& lock = Lock(a_manager);
			lock.Lock();
			stats.takenOffAgain += TakeOff(AnimationList(a_manager), take);
			lock.Unlock();
		}

		/** @brief Left is applied first, so a root in both stays owned. */
		void UpdateOwned(const std::vector<const RE::NiAVObject*>& a_left, const std::vector<const RE::NiAVObject*>& a_joined)
		{
			// It may be dead, so it is matched by key alone.
			for (const auto* root : a_left)
				if (const auto it = ownedTrees.find(root); it != ownedTrees.end()) {
					Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(it->second)));
					ownedTrees.erase(it);
				}
			// Alive because the installed tables hold it.
			for (const auto* root : a_joined)
				if (Engine::RttiIs(root, "BSTreeNode"))
					ownedTrees.try_emplace(root, RE::NiPointer<RE::NiAVObject>(const_cast<RE::NiAVObject*>(root)));
			for (const auto* root : a_left)
				owned.erase(root);
			for (const auto* root : a_joined)
				owned.insert(root);
			auto* manager = Manager();
			DrainAdds(manager);
			++stats.syncs;
			if (!manager)
				return;
			std::vector<RE::NiAVObject*> putBack;
			ankerl::unordered_dense::set<const RE::NiAVObject*> take(a_joined.begin(), a_joined.end());
			auto& lock = Lock(manager);
			lock.Lock();
			auto& list = AnimationList(manager);
			for (const auto* root : a_left)
				if (const auto it = owned.contains(root) ? detached.end() : detached.find(root); it != detached.end()) {
					list.push_back(it->second);
					putBack.push_back(it->second);
					detached.erase(it);
				}
			held.store(static_cast<std::uint32_t>(detached.size()), std::memory_order_relaxed);
			if (!take.empty())
				stats.takenOff += TakeOff(list, take);
			lock.Unlock();
			stats.putBack += putBack.size();
		}

		void FollowRoots(std::span<const void* const> a_nodes)
		{
			std::vector<const RE::NiAVObject*> left, joined;
			for (std::size_t r = 0, end = std::max(a_nodes.size(), followedRoots.size()); r < end; ++r) {
				const void* const was = r < followedRoots.size() ? followedRoots[r] : nullptr;
				const void* const is = r < a_nodes.size() ? a_nodes[r] : nullptr;
				if (was == is)
					continue;
				if (was)
					left.push_back(static_cast<const RE::NiAVObject*>(was));  // lifetime-ok: a key
				if (is)
					joined.push_back(static_cast<const RE::NiAVObject*>(is));  // lifetime-ok: the installed tables hold it
			}
			if (left.empty() && joined.empty())
				return;
			followedRoots.assign(a_nodes.begin(), a_nodes.end());
			UpdateOwned(left, joined);
		}
	}

	void Install()
	{
		if (installed)
			return;
		SceneWriter::FollowCall(SWF_HOOK_TREE_ANIM_ADD, &Hooks::Add, SWF_PHASE_POST);
		SceneWriter::AddFilter(SWF_FILTER_CALL(SWF_HOOK_TREE_ANIM_REMOVE), &Hooks::Remove);
		SceneWriter::FollowCall(SWF_HOOK_TREE_ANIM_CLEAR, &Hooks::Clear, SWF_PHASE_POST);
		installed = true;
		logger::info("[DCLF] tree animation list: owned trees are taken off the tree manager's animation list");
	}

	std::size_t OwnedCount()
	{
		return ownedTrees.size();
	}

	void AtUpdateEntry()
	{
		if (!installed)
			return;
		const auto& tables = Scene::FrameView::Get().AcceptedTables();
		FollowRoots(tables ? Extensions::RootListOf(*tables).nodes : std::span<const void* const>{});
		running = true;
	}

	void EndWorld()
	{
		if (installed)
			FollowRoots({});
	}

	void BeforeListLoop(std::byte* a_manager)
	{
		if (!installed || !running || !a_manager || !written.empty() || ownedTrees.empty())
			return;
		using FirstMultiBound = std::byte* (*)(const void*);
		static const auto firstMultiBound = reinterpret_cast<FirstMultiBound>(REL::Module::get().base() + TreeWind::Address::kTreeFirstMultiBound);
		// Alive while the lock is held, then by the reference taken here until AfterListLoop.
		auto& lock = Lock(a_manager, kTreeLock);
		lock.Lock();
		for (const auto& [tree, reference] : ownedTrees) {
			const bool visible = Extensions::OwnedRootVerdict(reference.get());
			auto* multiBound = firstMultiBound(reference.get());
			auto* bound = multiBound ? At<std::byte*>(multiBound, kMultiBound) : nullptr;
			auto* shape = bound ? At<std::byte*>(bound, kMultiBoundShape) : nullptr;
			if (!shape) {
				++stats.noMultiBound;
				continue;
			}
			auto* result = &At<std::int32_t>(shape, kShapeResult);
			written.push_back({ reference, result, *result });
			++stats.replaced[std::clamp<std::int32_t>(*result, 0, 2)];
			++(visible ? stats.treesIn : stats.treesOut);
			*result = visible ? 1 : 2;
		}
		lock.Unlock();
		stats.treeLoops += written.empty() ? 0 : 1;
	}

	void AfterListLoop()
	{
		// The references are released here, on the main thread.
		for (auto& entry : written)
			*entry.result = entry.engine;
		written.clear();
	}

	Counters Take()
	{
		auto c = std::exchange(stats, {});
		auto* manager = Manager();
		// Without the lock: only a count and a time, for the report.
		if (manager) {
			c.updateMs = At<float>(manager, 0x7C);  // the manager's own measure (AE 27093)
			c.listed = std::atomic_ref<std::uint32_t>(At<std::uint32_t>(manager, kAnimationList + 0x10)).load(std::memory_order_relaxed);
		}
		c.installed = installed;
		c.held = held.load(std::memory_order_relaxed);
		c.ownedTrees = ownedTrees.size();
		c.engineAdds = engineAdds.exchange(0);
		c.engineRemoves = engineRemoves.exchange(0);
		c.clears = clears.exchange(0);
		return c;
	}
}

namespace DCLF::Features::TreeWind
{
	namespace
	{
		[[maybe_unused]] const bool g_treeAnimationHolders = Snapshot::Holders::Register({ .name = "DCLF.TreeAnimation.OwnedTrees", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = TreeAnimation::OwnedCount() }; }, .holds = "a tree node DCLF animates, held while owned", .end = &TreeAnimation::EndWorld, .order = Snapshot::Holders::EndOrder::OwnedTrees });
	}

	void RegisterAnimation(Api::InstallContext& a_context)
	{
		if (a_context.RegisterOwnedRootsObserver({ .updateEntry = &TreeAnimation::AtUpdateEntry }))
			TreeAnimation::Install();
		TreeList::Install();
		TreeWalk::Install();
	}
}
