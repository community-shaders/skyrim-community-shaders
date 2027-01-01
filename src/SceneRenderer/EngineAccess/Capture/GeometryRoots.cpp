// The parentless nodes that geometries draw, joined to the world and taken out of it with their geometries. See GeometryRoots.h.

#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"

#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/EngineAccess/Capture/KeyCounts.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "Utils/WhileHeld.h"

namespace SceneRenderer::GeometryRoots
{
	namespace
	{
		// Keys only. The engine's edits come on any thread.
		KeyCounts<> g_listed, g_hidden;
		// Each geometry with a listed node, and what is above it: once for every such geometry below. A child edit above one takes it out and in
		// again, so these are the live chains.
		KeyCounts<> g_chains;
		// Listed nodes whose capture an exception ended, so the scene lacks them. The next capture of their geometry takes them again.
		KeyCounts<> g_uncaptured;

		struct Change
		{
			RE::NiPointer<RE::NiNode> joined;  // holder: DCLF.GeometryRoots
			const void* left = nullptr;
		};
		RenderGraph::Frame::EventQueue<Change> g_changes;
		// The main thread's (Take).
		std::vector<RE::NiPointer<RE::NiNode>> g_held;  // holder: DCLF.GeometryRoots

		[[maybe_unused]] const bool g_geometryRootsHolder = Snapshot::Holders::Register({ .name = "DCLF.GeometryRoots", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = g_held.size() }; }, .holds = "the node a geometry in the world draws, until the geometry's detach" });

		RE::NiNode* RootOf(const RE::BSGeometry& a_geometry)
		{
			auto* root = const_cast<RE::BSGeometry&>(a_geometry).GetRTTI() == Api::GeometryRootClass() ? Api::GeometryRootOf(a_geometry) : nullptr;
			return root && !root->parent ? root : nullptr;  // lifetime-ok: its live geometry holds it
		}

		/** @brief a_visit(geometry, root) for each geometry under a_root that draws a node. The subtree is alive in the caller's hook. */
		template <class Visit>
		void ForEachOwner(const RE::NiAVObject& a_root, Visit&& a_visit)
		{
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				if (const auto* geometry = a_object.AsGeometry())
					if (auto* root = RootOf(*geometry))
						a_visit(*geometry, *root);
			});
		}

		/** @brief a_visit(object) for a_object and each parent above it, in a hook that holds the chain. */
		template <class Visit>
		void ForEachAbove(const RE::NiAVObject& a_object, Visit&& a_visit)
		{
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* at = &a_object; at && depth <= Engine::kMaxParentDepth; at = at->parent, ++depth)  // lifetime-ok: in a hook that holds the chain
				a_visit(*at);
		}

		/** @brief Whether a_object is hidden, or anything above it. A system can be under another system's node. */
		bool ChainHidden(const RE::NiAVObject& a_object)
		{
			bool hidden = false;
			ForEachAbove(a_object, [&](const RE::NiAVObject& a_above) { hidden = hidden || a_above.GetFlags().any(RE::NiAVObject::Flag::kHidden) || Hidden(a_above); });
			return hidden;
		}

		void Join(const RE::BSGeometry& a_geometry, RE::NiNode& a_node)
		{
			// An attach above one already in the world captures it again. The game half's retakes come here too, so the first to add it
			// lists it.
			if (!g_listed.Add(&a_node)) {
				g_listed.Remove(&a_node);
				if (!g_uncaptured.Set(&a_node, false))
					return;
			} else {
				if (ChainHidden(a_geometry))
					g_hidden.Set(&a_node, true);
				ForEachAbove(a_geometry, [](const RE::NiAVObject& a_object) { g_chains.Add(&a_object); });
				inWorld.fetch_add(1, std::memory_order_acq_rel);
			}
			Util::RunToEnd([&] { SceneTracker::Get().PushAttached(&a_node); },
				[&](bool a_abnormal) {
					// Still listed, since it is in the world: its geometry's detach takes it out as any other.
					if (a_abnormal)
						g_uncaptured.Set(&a_node, true);
				});
			g_changes.Push(Change{ .joined = RE::NiPointer<RE::NiNode>(&a_node) });
			// After both pushes: the category capture that sees the count finds them.
			SceneTracker::CountUnheldEdit();
		}

		/** @brief a_node, which a_geometry draws, is hidden as its geometry is now. An event where that changes it. */
		void Follow(const RE::BSGeometry& a_geometry, RE::NiNode& a_node)
		{
			if (!g_listed.Has(&a_node) || !g_hidden.Set(&a_node, ChainHidden(a_geometry)))
				return;
			Scene::PushHiddenUpdate(&a_node);
		}
	}

	bool Listed(const void* a_object)
	{
		return Any() && a_object && g_listed.Has(a_object);
	}

	bool Hidden(const RE::NiAVObject& a_object)
	{
		return Any() && !a_object.parent && g_hidden.Has(&a_object);
	}

	std::vector<const RE::BSGeometry*> OwnersIn(const SceneCapture::Records& a_captured)
	{
		std::vector<const RE::BSGeometry*> out;
		for (const auto& record : a_captured.geometries)
			if (record.type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kParticles))
				if (const auto* geometry = static_cast<const RE::BSGeometry*>(record.key); RootOf(*geometry))  // lifetime-ok: in the attach's hook
					out.push_back(geometry);
		return out;
	}

	void Joined(const std::vector<const RE::BSGeometry*>& a_owners)
	{
		for (const auto* geometry : a_owners)
			if (auto* node = RootOf(*geometry))
				Join(*geometry, *node);
	}

	void JoinedUnder(const RE::NiAVObject& a_root)
	{
		ForEachOwner(a_root, &Join);
	}

	void Leaving(const RE::NiAVObject& a_root)
	{
		if (!Any())
			return;
		ForEachOwner(a_root, [](const RE::BSGeometry& a_geometry, RE::NiNode& a_node) {
			if (!g_listed.Has(&a_node))
				return;
			// Still listed, so the detach is seen as one in the world.
			SceneTracker::Get().PushDetached(&a_node);
			g_listed.Remove(&a_node);
			g_hidden.Set(&a_node, false);
			g_uncaptured.Set(&a_node, false);
			ForEachAbove(a_geometry, [](const RE::NiAVObject& a_object) { g_chains.Remove(&a_object); });
			inWorld.fetch_sub(1, std::memory_order_acq_rel);
			g_changes.Push(Change{ .left = &a_node });
			SceneTracker::CountUnheldEdit();
		});
	}

	void NoteHidden(const RE::NiAVObject& a_object)
	{
		// Some stores come while the object is made, when it has no class to walk by yet.
		if (!Any() || !g_chains.Has(&a_object))
			return;
		ForEachOwner(a_object, &Follow);
	}

	void Recheck(const RE::BSGeometry& a_geometry)
	{
		if (Any())
			if (auto* node = RootOf(a_geometry))
				Follow(a_geometry, *node);
	}

	const std::vector<RE::NiPointer<RE::NiNode>>& Take()
	{
		auto& held = g_held;
		// Each change is followed by a gather, which takes it here.
		g_listed.Fold(32);
		g_hidden.Fold(32);
		g_uncaptured.Fold(32);
		g_chains.Fold(256);
		g_changes.Drain([&held](Change&& a_change) {
			if (a_change.joined) {
				held.push_back(std::move(a_change.joined));
				return;
			}
			const auto at = std::ranges::find(held, a_change.left, [](const auto& a_node) { return static_cast<const void*>(a_node.get()); });
			if (at == held.end())
				return;
			// Perhaps the last reference to its meshes.
			Snapshot::Retire::PushOwner(std::make_shared<RE::NiPointer<RE::NiNode>>(std::move(*at)));
			held.erase(at);
		});
		return held;
	}
}
