// The scene index (SceneIndex.h) against a plain model, over random attaches, detaches, moves, address reuse, kept sets and prunes.
// The scene here is a small tree of plain objects. The handlers below read it as ScenePublish's read the engine.

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <set>

using namespace DCLF::ScenePublish;

namespace
{
	enum class Gate : std::uint8_t
	{
		None,
		Room,
		Shared
	};

	struct Object;
	/** @brief A counted reference, as NiPointer: an object is freed once nothing holds it. */
	struct Ref
	{
		std::shared_ptr<Object> object;
		explicit operator bool() const { return object != nullptr; }
	};

	struct alignas(64) Object : std::enable_shared_from_this<Object>
	{
		Object* parent = nullptr;
		std::vector<std::shared_ptr<Object>> children;
		bool geometry = false, ordered = false, fade = false;
		Gate gate = Gate::None;
		const void* owner = nullptr;  // a reference's key
		const void* property = nullptr;
		const void* alpha = nullptr;
		~Object()
		{
			for (const auto& child : children)
				child->parent = nullptr;
		}
	};

	struct Types
	{
		struct NodeValues
		{
			int bound = 0;
		};
		struct PropertyValues
		{
			int flags = 0;
		};
		struct AlphaValues
		{
			int flags = 0;
		};
		struct PlacementEntry
		{
			int values = 0;
		};
		using GeometryRef = Ref;
		using NodeRef = Ref;
		using GateKind = Gate;
		using FormType = int;
		using FormID = int;
	};
	using Index = SceneIndex<Types>;
	using Structure = Index::Structure;

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "SceneIndexTests: %s\n", a_what);
		std::abort();
	}

	void Require(const IndexReport& a_report, const char* a_what)
	{
		if (!a_report.Differences())
			return;
		for (const auto& kind : a_report.kinds) {
			std::fprintf(stderr, "%s x%llu", kind.name.c_str(), static_cast<unsigned long long>(kind.count));
			for (const auto& example : kind.examples)
				std::fprintf(stderr, " [%s]", example.c_str());
			std::fprintf(stderr, "\n");
		}
		Require(false, a_what);
	}

	template <class Visit>
	void ForEachUnder(Object& a_root, Visit&& a_visit)
	{
		a_visit(a_root);
		for (const auto& child : a_root.children)
			ForEachUnder(*child, a_visit);
	}

	/** @brief The handlers of ScenePublish.cpp, over the test's objects. */
	struct Handlers
	{
		bool walks = false;  // detaches walk the tree again (the check's handlers) instead of cutting the stored chains
		std::atomic<std::uint64_t> order{ 0 };
		Index index{ order, nullptr };
		std::vector<Ref> released;
		std::uint64_t now = 0;

		static Structure Walk(const Object& a_geometry, const Object* a_detaching)
		{
			Structure out;
			const auto own = [&](const Object& a_object) {
				if (!a_object.owner)
					return;
				out.owners.push_back(a_object.owner);
				out.ownersAt.push_back(static_cast<std::uint16_t>(out.chain.size()));
			};
			own(a_geometry);
			if (&a_geometry == a_detaching)
				return out;
			for (const Object* node = a_geometry.parent; node; node = node == a_detaching ? nullptr : node->parent) {
				out.chain.push_back(node);
				if (node->gate != Gate::None)
					out.gates.push_back({ static_cast<std::uint16_t>(out.chain.size() - 1), node->gate });
				if (!out.ordered && node->ordered)
					out.ordered = node;
				if (node->fade)
					out.fadeNodes.emplace_back(node, kNotFound);
				own(*node);
			}
			return out;
		}

		static Index::SortNodes OrdinalsOf(std::set<const Object*>& a_nodes, const Object* a_skip)
		{
			Index::SortNodes out;
			for (const Object* node : a_nodes) {
				auto& ordinals = out.emplace_back(node, Index::Ordinals{}).second;
				std::uint32_t next = 0;
				const auto visit = [&](const auto& a_self, const Object& a_object) -> void {
					for (const auto& child : a_object.children) {
						if (child.get() == a_skip)
							continue;
						if (child->geometry)
							ordinals.emplace(child.get(), next++);
						a_self(a_self, *child);
					}
				};
				visit(visit, *node);
			}
			return out;
		}

		static void SortNodes(const Structure& a_structure, std::set<const Object*>& a_out)
		{
			if (a_structure.ordered)
				a_out.insert(static_cast<const Object*>(a_structure.ordered));
			for (const auto& [node, at] : a_structure.fadeNodes)
				a_out.insert(static_cast<const Object*>(node));
		}

		void WatchNode(Object& a_node, bool a_world)
		{
			index.nodes.Watch(&a_node, 0);
			if (a_world) {
				index.nodes.SetWorld(&a_node, true);
				index.NoteBack(&a_node);
			}
			const std::unique_lock lock(index.boundLock);
			auto [it, fresh] = index.boundNodes.try_emplace(&a_node);
			it->second.world |= a_world;
			Index::NoteWorld(index.boundDeparted, &a_node, it->second.world);
			if (!fresh)
				return;
			it->second.node = { a_node.shared_from_this() };
			it->second.keys = { &a_node };
			if (a_node.owner)
				it->second.keys.push_back(a_node.owner);
			for (const void* key : it->second.keys)
				index.boundKeys[key].push_back(&a_node);
		}

		void Seed(Object& a_root)
		{
			std::vector<Index::Walked> walked;
			std::set<const Object*> sortNodes;
			ForEachUnder(a_root, [&](Object& a_object) {
				if (!a_object.geometry)
					return;
				index.NoteBack(&a_object);
				index.geometries.Watch(&a_object, 0);
				const bool wasWorld = index.geometries.IsWorld(&a_object);
				index.geometries.SetWorld(&a_object, true);
				index.geometries.Write(&a_object, ++order, [&](GeometryValues& a_values) {
					a_values = { a_object.property, a_object.alpha, nullptr };
					return true;
				});
				index.properties.Watch(a_object.property, 0);
				if (a_object.alpha)
					index.alphas.Watch(a_object.alpha, 0);
				if (!wasWorld) {
					index.properties.AddUser(a_object.property);
					index.alphas.AddUser(a_object.alpha);
				}
				WatchNode(*a_object.parent, true);
				auto& at = walked.emplace_back();
				at.geometry = &a_object;
				at.structure = Walk(a_object, nullptr);
				at.structure.geometry = { a_object.shared_from_this() };
				at.structure.world = true;
				if (at.structure.ordered)
					WatchNode(*const_cast<Object*>(static_cast<const Object*>(at.structure.ordered)), true);
				SortNodes(at.structure, sortNodes);
				auto& shard = index.PlacementShardOf(&a_object);
				const std::scoped_lock lock(shard.lock);
				shard.map.try_emplace(&a_object);
			});
			index.LinkWalked(walked, OrdinalsOf(sortNodes, nullptr));
		}

		void Leave(Object& a_root)
		{
			Index::Leaving leaving;
			leaving.root = walks ? nullptr : &a_root;
			ForEachUnder(a_root, [&](Object& a_object) {
				(a_object.geometry ? leaving.geometries : leaving.nodes).push_back(&a_object);
				const void* owner = nullptr;
				for (const Object* at = &a_object; at && !owner; at = at->parent)
					owner = at->owner;
				leaving.left.push_back({ &a_object, { 0, owner } });
			});
			index.Leave(leaving, now, [&](Ref&& a_reference) { released.push_back(std::move(a_reference)); });
		}

		/** @brief a_child attached under a_parent (a_detached false), or about to leave it. */
		void Restructure(Object& a_child, Object* a_parent, bool a_attached)
		{
			if (!a_attached && !walks) {
				index.Cut(&a_child);
				return;
			}
			std::set<const Object*> sortNodes;
			std::vector<Index::Walked> walked;
			{
				const std::shared_lock lock(index.structureLock);
				for (const Object* at = a_parent; at; at = at->parent)
					if (index.sorted.contains(at))
						sortNodes.insert(at);
				if (const auto it = index.under.find(&a_child); it != index.under.end())
					for (const void* geometry : it->second)
						walked.push_back({ geometry, {} });
				if (index.structures.contains(&a_child))
					walked.push_back({ &a_child, {} });
				for (auto& at : walked) {
					auto reference = index.structures.find(at.geometry)->second.geometry;
					at.structure = Walk(*reference.object, a_attached ? nullptr : &a_child);
					at.structure.geometry = std::move(reference);
					SortNodes(at.structure, sortNodes);
				}
			}
			for (const auto& at : walked)
				if (at.structure.ordered)
					WatchNode(*const_cast<Object*>(static_cast<const Object*>(at.structure.ordered)), false);
			index.LinkWalked(walked, OrdinalsOf(sortNodes, a_attached ? nullptr : &a_child));
		}

		void Prune(std::uint64_t a_version, const KeySet& a_live)
		{
			Index::Pruning pruning;
			index.StartPrune(pruning, a_version);
			std::size_t dropped = 0;
			while (index.PruneSlice(
				pruning, [&](std::vector<const void*>& a_keys) { std::erase_if(a_keys, [&](const void* a_key) { return a_live.contains(a_key); }); },
				[&](Ref&& a_reference) { released.push_back(std::move(a_reference)); }, dropped)) {}
		}

		void Keep(const void* a_geometry, std::uint64_t a_version)
		{
			GeometryValues values;
			if (!index.geometries.Get(a_geometry, values))
				return;
			index.geometries.Watch(a_geometry, a_version);
			index.properties.Watch(values.property, a_version);
			if (values.alpha)
				index.alphas.Watch(values.alpha, a_version);
			const std::unique_lock lock(index.structureLock);
			if (const auto it = index.structures.find(a_geometry); it != index.structures.end())
				it->second.kept = a_version;
		}
	};

	/** @brief What the index should hold, kept the plain way. */
	struct Model
	{
		struct Entry
		{
			std::vector<const void*> chain;
			bool world = true;
			std::uint64_t kept = 0;
		};
		std::map<const void*, Entry> entries;

		void Seed(Object& a_root)
		{
			ForEachUnder(a_root, [&](Object& a_object) {
				if (!a_object.geometry)
					return;
				auto& entry = entries[&a_object];
				entry.world = true;
			});
		}
		static std::vector<const void*> ChainOf(const void* a_geometry, const Object* a_top)
		{
			std::vector<const void*> chain;
			for (const auto* at = static_cast<const Object*>(a_geometry); at != a_top && at->parent; at = at->parent)
				chain.push_back(at->parent);
			return chain;
		}
		/** @brief The chains of the geometries the index has under a_child, as the tree has them, up to a_child when it is leaving. */
		void Edit(Object& a_child, bool a_attached)
		{
			for (auto& [geometry, entry] : entries)
				if (geometry == &a_child || std::ranges::find(entry.chain, static_cast<const void*>(&a_child)) != entry.chain.end())
					entry.chain = ChainOf(geometry, a_attached ? nullptr : &a_child);
		}
		void Walk(Object& a_root)
		{
			ForEachUnder(a_root, [&](Object& a_object) {
				if (const auto it = entries.find(&a_object); it != entries.end())
					it->second.chain = ChainOf(&a_object, nullptr);
			});
		}
		void Leave(Object& a_root)
		{
			ForEachUnder(a_root, [&](Object& a_object) {
				if (const auto it = entries.find(&a_object); it != entries.end()) {
					it->second.world = false;
					if (!it->second.kept)
						entries.erase(it);
				}
			});
		}

		void Check(Index& a_index) const
		{
			Require(a_index.structures.size() == entries.size(), "the index holds other geometries than the model");
			for (const auto& [geometry, entry] : entries) {
				const auto it = a_index.structures.find(geometry);
				Require(it != a_index.structures.end(), "a geometry of the model is missing");
				Require(it->second.chain == entry.chain, "a chain differs from the model's");
				Require(it->second.world == entry.world && it->second.kept == entry.kept, "a mark differs from the model's");
				Require(a_index.geometries.IsWorld(geometry) == entry.world, "a record's world mark differs from the model's");
			}
		}
	};

	/** @brief The tree, its edits and what they feed. */
	struct Scene
	{
		explicit Scene(std::uint32_t a_seed) :
			random(a_seed)
		{
			root = std::make_shared<Object>();
			root->fade = true;
			walked.walks = true;
		}

		std::mt19937 random;
		std::shared_ptr<Object> root;
		std::vector<std::shared_ptr<Object>> loose;  // subtrees out of the world
		std::array<int, 6> keys{};                   // owners' and shared properties' addresses
		Handlers handlers, walked;
		Model model;
		std::uint64_t version = 0;

		std::uint32_t Pick(std::size_t a_count) { return std::uniform_int_distribution<std::uint32_t>(0, static_cast<std::uint32_t>(a_count - 1))(random); }

		std::shared_ptr<Object> Make(int a_depth)
		{
			auto object = std::make_shared<Object>();
			object->geometry = a_depth == 0 || Pick(4) == 0;
			if (Pick(5) == 0)
				object->owner = &keys[Pick(3)];
			if (object->geometry) {
				object->property = &keys[3 + Pick(2)];
				object->alpha = Pick(2) ? &keys[5] : nullptr;
				return object;
			}
			object->ordered = Pick(6) == 0;
			object->fade = Pick(4) == 0;
			object->gate = static_cast<Gate>(Pick(8) < 6 ? 0 : 1 + Pick(2));
			// Each part's attach is an event, as a loader's are: what the index holds of an earlier object at its address is walked again.
			for (std::uint32_t i = 0, count = 1 + Pick(4); i < count; ++i)
				Attach(Make(a_depth - 1), *object, false);
			return object;
		}

		Object* PickNode(Object& a_root, bool a_leaves)
		{
			std::vector<Object*> nodes;
			ForEachUnder(a_root, [&](Object& a_object) {
				if (a_leaves ? &a_object != &a_root : !a_object.geometry)
					nodes.push_back(&a_object);
			});
			return nodes.empty() ? nullptr : nodes[Pick(nodes.size())];
		}

		void Attach(std::shared_ptr<Object> a_child, Object& a_parent, bool a_inWorld)
		{
			a_child->parent = &a_parent;
			a_parent.children.insert(a_parent.children.begin() + Pick(a_parent.children.size() + 1), a_child);
			Feed([&](Handlers& a_handlers) { a_handlers.Restructure(*a_child, &a_parent, true); });
			model.Edit(*a_child, true);
			if (!a_inWorld)
				return;
			Feed([&](Handlers& a_handlers) { a_handlers.Seed(*a_child); });
			model.Seed(*a_child);
			model.Walk(*a_child);
		}

		std::shared_ptr<Object> Detach(Object& a_child, bool a_inWorld)
		{
			if (a_inWorld) {
				Feed([&](Handlers& a_handlers) { a_handlers.Leave(a_child); });
				model.Leave(a_child);
			}
			Feed([&](Handlers& a_handlers) { a_handlers.Restructure(a_child, a_child.parent, false); });
			model.Edit(a_child, false);
			auto child = a_child.shared_from_this();
			std::erase(a_child.parent->children, child);
			a_child.parent = nullptr;
			return child;
		}

		void KeepAndPrune()
		{
			++version;
			KeySet live;
			for (auto& [geometry, entry] : model.entries)
				if (Pick(3) == 0) {
					Feed([&](Handlers& a_handlers) { a_handlers.Keep(geometry, version); });
					entry.kept = version;
				} else if (Pick(6) == 0)
					live.insert(geometry);
			if (Pick(3))
				return;
			Feed([&](Handlers& a_handlers) { a_handlers.Prune(version, live); });
			std::erase_if(model.entries, [&](const auto& a_at) { return !a_at.second.world && a_at.second.kept < version && !live.contains(a_at.first); });
		}

		void Step()
		{
			Feed([](Handlers& a_handlers) { a_handlers.now += Index::kLeftKeptNs / 64; });
			switch (Pick(8)) {
			case 0:
			case 1:
				Attach(Make(3), *PickNode(*root, false), true);
				break;
			case 2:
				if (!loose.empty()) {
					const auto at = loose.begin() + Pick(loose.size());
					auto child = *at;
					loose.erase(at);
					Attach(std::move(child), *PickNode(*root, false), true);
				}
				break;
			case 3:
			case 4:
				if (auto* child = PickNode(*root, true))
					loose.push_back(Detach(*child, true));
				break;
			case 5:
				// A move: a detach and an attach of the same child.
				if (auto* child = PickNode(*root, true)) {
					auto moved = Detach(*child, true);
					Attach(std::move(moved), *PickNode(*root, false), true);
				}
				break;
			case 6:
				// An edit out of the world: a part leaves a loose subtree. It, or the subtree, may go for good, and its address be reused.
				if (!loose.empty()) {
					auto& from = loose[Pick(loose.size())];
					if (auto* child = PickNode(*from, true); child && Pick(2))
						Detach(*child, false);
					else
						loose.erase(loose.begin() + (&from - loose.data()));
				}
				break;
			default:
				KeepAndPrune();
				break;
			}
			Feed([](Handlers& a_handlers) { a_handlers.released.clear(); });
		}

		template <class Edit>
		void Feed(Edit&& a_edit)
		{
			a_edit(handlers);
			a_edit(walked);
		}

		void Check()
		{
			model.Check(handlers.index);
			IndexReport report;
			handlers.index.Check(report);
			Require(report, "the index's maps differ from its structures'");
			handlers.index.Compare(walked.index, report);
			Require(report, "the index differs from the one whose detaches walk the tree");
			Require(!report.leftOwners, "a left structure's references differ, and nothing clears one here");
		}
	};

	void RandomEdits()
	{
		for (std::uint32_t seed = 1; seed <= 40; ++seed) {
			Scene scene(seed);
			for (int step = 0; step < 400; ++step) {
				scene.Step();
				scene.Check();
			}
			// Everything leaves and no kept set reads it: nothing may stay.
			while (!scene.root->children.empty())
				scene.Detach(*scene.root->children.front(), true);
			scene.handlers.Leave(*scene.root);
			scene.walked.Leave(*scene.root);
			scene.handlers.Prune(~std::uint64_t{ 0 }, {});
			auto& index = scene.handlers.index;
			Require(index.structures.empty() && index.under.empty() && index.sorted.empty() && index.placementKeys.empty() && index.boundNodes.empty() &&
						index.boundKeys.empty() && !index.geometries.Size() && !index.properties.Size() && !index.alphas.Size() && !index.nodes.Size(),
				"the index holds something after everything left");
		}
	}

	/** @brief Compare names what differs: without this a comparison that looks at nothing would pass. */
	void CompareFindsDifferences()
	{
		Scene one(7), two(7);
		const auto tree = one.Make(3);
		one.handlers.Seed(*[&] {
			one.Attach(tree, *one.root, false);
			return tree.get();
		}());
		two.handlers.Seed(*tree);
		IndexReport same;
		one.handlers.index.Compare(two.handlers.index, same);
		Require(same, "two indexes fed alike differ");
		auto& structure = two.handlers.index.structures.begin()->second;
		structure.chain.pop_back();
		structure.world = false;
		two.handlers.index.properties.AddUser(&one.keys[3]);
		two.handlers.index.properties.AddUser(&one.keys[4]);
		IndexReport differs;
		one.handlers.index.Compare(two.handlers.index, differs);
		const auto names = [&](const char* a_kind) { return std::ranges::find(differs.kinds, a_kind, &IndexReport::Kind::name) != differs.kinds.end(); };
		Require(names("structure: chain") && names("structure: world") && names("property record: users"), "a difference was not reported");
		IndexReport self;
		two.handlers.index.Check(self);
		Require(self.Differences() != 0, "an index that differs from its own structures passed");
	}
}

int main()
{
	RandomEdits();
	CompareFindsDifferences();
	std::puts("SceneIndexTests passed");
	return 0;
}
