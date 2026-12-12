// The scene index (SceneIndex.h) against a plain model, over random attaches, detaches, moves, address reuse, kept sets and prunes, with
// the leaves done at once, late, in the middle of an attach and on another thread. Then each race a late leave can meet, one at a time.
// The scene here is a small tree of plain objects. The handlers below read it as ScenePublish's read the engine.

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <thread>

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

	/** @brief Gives the address freed last to the next object, as the engine's allocator often does. */
	template <class T>
	struct Reusing
	{
		using value_type = T;
		Reusing() = default;
		template <class U>
		Reusing(const Reusing<U>&)
		{}
		static std::vector<void*>& Free()
		{
			static auto* blocks = new std::vector<void*>();
			return *blocks;
		}
		static std::mutex& Lock()
		{
			static auto* lock = new std::mutex();
			return *lock;
		}
		T* allocate(std::size_t a_count)
		{
			Require1(a_count);
			const std::scoped_lock lock(Lock());
			if (!Free().empty()) {
				void* block = Free().back();
				Free().pop_back();
				return static_cast<T*>(block);
			}
			return static_cast<T*>(::operator new(sizeof(T), std::align_val_t(64)));
		}
		void deallocate(T* a_block, std::size_t)
		{
			const std::scoped_lock lock(Lock());
			Free().push_back(a_block);
		}
		static void Require1(std::size_t a_count)
		{
			if (a_count != 1)
				std::abort();
		}
		bool operator==(const Reusing&) const { return true; }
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

	/** @brief The numbers of the edits, as SceneCapture's: an attach holds its number open until it ends. */
	struct Numbers
	{
		std::mutex lock;
		std::uint64_t last = 0;
		std::multiset<std::uint64_t> open;

		std::uint64_t Next()
		{
			const std::scoped_lock held(lock);
			return ++last;
		}
		std::uint64_t Floor()
		{
			const std::scoped_lock held(lock);
			return open.empty() ? last + 1 : (std::min)(*open.begin(), last + 1);
		}
		struct Hold
		{
			Numbers& numbers;
			std::multiset<std::uint64_t>::iterator at;
			explicit Hold(Numbers& a_numbers) :
				numbers(a_numbers)
			{
				const std::scoped_lock held(numbers.lock);
				at = numbers.open.insert(numbers.last + 1);
			}
			~Hold()
			{
				const std::scoped_lock held(numbers.lock);
				numbers.open.erase(at);
			}
		};
	};

	std::shared_ptr<Object> MakeObject() { return std::allocate_shared<Object>(Reusing<Object>{}); }

	/** @brief The handlers of ScenePublish.cpp, over the test's objects. */
	struct Handlers
	{
		bool walks = false;  // detaches walk the tree and take it out at once (the check's handlers) instead of leaving it to LeaveSlice
		std::atomic<std::uint64_t> order{ 0 };
		Index index{ order, nullptr };
		std::vector<Ref> released;
		std::uint64_t now = 0;
		Index::LeaveRun run;
		Index::LeaveWork work;
		std::function<void()> between;  // called between the steps of a seed

		void Between()
		{
			if (between)
				between();
		}

		static Structure Walk(const Object& a_geometry, const Object* a_detaching)
		{
			Structure out;
			const auto own = [&](const Object& a_object) {
				if (!a_object.owner)
					return;
				const int form = static_cast<int>(reinterpret_cast<std::uintptr_t>(a_object.owner) & 0xFFFF);
				if (out.owners.empty())
					out.ownerType = out.ownerID = form;
				out.owners.push_back(a_object.owner);
				out.ownerForms.push_back({ form, form });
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

		void WatchNode(Object& a_node, std::uint64_t a_ticket)
		{
			if (index.BoundSince(&a_node, a_ticket))
				return;
			index.nodes.Enter(&a_node, a_ticket);
			Between();
			index.nodes.Write(&a_node, ++order, [](auto&) { return true; });
			Index::BoundNode bound;
			bound.node = { a_node.shared_from_this() };
			bound.keys = { &a_node };
			std::uint16_t up = 0;
			for (const Object* at = &a_node; at && !bound.owner; at = at->parent, ++up) {
				bound.owner = at->owner;
				bound.ownerAt = up;
			}
			bound.ownerType = bound.ownerID = static_cast<int>(reinterpret_cast<std::uintptr_t>(bound.owner) & 0xFFFF);
			if (bound.owner)
				bound.keys.push_back(bound.owner);
			for (const Object* at = a_node.parent; at; at = at->parent)
				bound.chain.push_back(at);
			bound.world = true;
			bound.ticket = a_ticket;
			index.Bind(&a_node, std::move(bound));
			Between();
		}

		template <class V>
		void Use(Records<V>& a_records, const void* a_key)
		{
			if (a_key && !a_records.AddUser(a_key))
				a_records.Use(a_key, ++order, V{});
		}

		/** @brief An in-world attach numbered a_ticket. */
		void Seed(Object& a_root, std::uint64_t a_ticket)
		{
			std::vector<const void*> objects;
			ForEachUnder(a_root, [&](Object& a_object) { objects.push_back(&a_object); });
			index.NoteBack(objects, a_ticket);
			Between();
			for (const void* node : index.BoundInWorld(objects))
				WatchNode(*const_cast<Object*>(static_cast<const Object*>(node)), a_ticket);
			std::vector<Index::Walked> walked;
			std::set<const Object*> sortNodes;
			std::vector<Object*> seeded;
			ForEachUnder(a_root, [&](Object& a_object) {
				if (!a_object.geometry)
					return;
				Use(index.properties, a_object.property);
				Use(index.alphas, a_object.alpha);
				Between();
				GeometryValues before;
				const auto result = index.geometries.Seed(&a_object, a_ticket, ++order, { a_object.property, a_object.alpha, nullptr }, before);
				Between();
				if (result == Records<GeometryValues>::Seeded::Again) {
					index.properties.RemoveUser(before.property);
					index.alphas.RemoveUser(before.alpha);
				} else if (result != Records<GeometryValues>::Seeded::Entered) {
					index.properties.RemoveUser(a_object.property);
					index.alphas.RemoveUser(a_object.alpha);
				}
				Between();
				if (a_object.parent)
					WatchNode(*a_object.parent, a_ticket);
				if (a_object.owner)
					WatchNode(a_object, a_ticket);
				auto& at = walked.emplace_back();
				at.geometry = &a_object;
				at.structure = Walk(a_object, nullptr);
				at.structure.geometry = { a_object.shared_from_this() };
				at.structure.world = true;
				at.structure.ticket = a_ticket;
				Between();
				if (at.structure.ordered)
					WatchNode(*const_cast<Object*>(static_cast<const Object*>(at.structure.ordered)), a_ticket);
				SortNodes(at.structure, sortNodes);
				seeded.push_back(&a_object);
			});
			index.LinkWalked(walked, OrdinalsOf(sortNodes, nullptr));
			Between();
			for (const Object* geometry : seeded) {
				const std::shared_lock structures(index.structureLock);
				if (!index.SeedsPlacement(geometry, a_ticket))
					continue;
				auto& shard = index.PlacementShardOf(geometry);
				const std::scoped_lock lock(shard.lock);
				auto& placed = shard.map.try_emplace(geometry).first->second;
				placed.ticket = (std::max)(placed.ticket, a_ticket);
			}
		}

		auto Release()
		{
			return [this](Ref&& a_reference) { released.push_back(std::move(a_reference)); };
		}

		/** @brief An in-world detach. */
		void Leave(Object& a_root, std::uint64_t a_ticket)
		{
			if (!walks) {
				index.NoteLeave(&a_root, now, false, [&] { return a_ticket; });
				return;
			}
			Index::Leaving leaving;
			leaving.root = &a_root;
			ForEachUnder(a_root, [&](Object& a_object) {
				(a_object.geometry ? leaving.geometries : leaving.nodes).push_back(&a_object);
				// An object the index never held is unknown before and after.
				if (!index.HeldInWorld(&a_object))
					return;
				Index::LeftObject left;
				for (const Object* at = &a_object; at && !left.owner; at = at->parent)
					left.owner = at->owner;
				left.ownerType = left.ownerID = static_cast<int>(reinterpret_cast<std::uintptr_t>(left.owner) & 0xFFFF);
				leaving.left.push_back({ &a_object, left });
			});
			index.Leave(leaving, a_ticket, now, Release());
			WalkAgain(a_root, [&](const Structure& a_structure) { return a_structure.ticket == a_ticket; });
		}

		/** @brief a_root leaves its parent and stays in the world. */
		void Cut(Object& a_root, std::uint64_t a_ticket)
		{
			if (walks) {
				WalkAgain(a_root, [](const Structure& a_structure) { return a_structure.world; });
				index.CutBoundUnder(&a_root);
				return;
			}
			index.Cut(&a_root);
			index.NoteLeave(&a_root, now, true, [&] { return a_ticket; });
		}

		/** @brief The chains of the structures under a_root that a_which names, as the tree has them up to a_root. */
		template <class Which>
		void WalkAgain(Object& a_root, Which&& a_which)
		{
			std::set<const Object*> sortNodes;
			std::vector<Index::Walked> walked;
			{
				const std::shared_lock lock(index.structureLock);
				const auto walk = [&](const void* a_geometry) {
					const auto it = index.structures.find(a_geometry);
					if (it == index.structures.end() || !a_which(it->second))
						return;
					auto& at = walked.emplace_back();
					at.geometry = a_geometry;
					at.structure = Walk(*it->second.geometry.object, &a_root);
					at.structure.geometry = it->second.geometry;
					SortNodes(at.structure, sortNodes);
				};
				walk(&a_root);
				if (const auto it = index.under.find(&a_root); it != index.under.end())
					for (const void* geometry : it->second)
						walk(geometry);
			}
			index.LinkWalked(walked, OrdinalsOf(sortNodes, &a_root));
		}

		/** @brief Up to a_slices slices of the late leaves. False when none is left to do now. */
		bool Run(Numbers& a_numbers, std::size_t a_slices = ~std::size_t{ 0 })
		{
			for (; a_slices; --a_slices)
				if (index.LeaveSlice(run, [&] { return a_numbers.Floor(); }, ~std::uint64_t{ 0 }, Release(), work) != Index::LeaveState::More)
					return false;
			return true;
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
		/** @brief The geometries of a_child's that are the world's end their chains at it. */
		void Cut(Object& a_child)
		{
			ForEachUnder(a_child, [&](Object& a_object) {
				if (const auto it = entries.find(&a_object); it != entries.end() && it->second.world)
					it->second.chain = ChainOf(&a_object, &a_child);
			});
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
					it->second.chain = ChainOf(&a_object, &a_root);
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

	/** @brief The world of a_handlers' index is the live geometries under a_roots, with their chains, records and placements, and nothing else. */
	void CheckWorld(Index& a_index, std::span<Object* const> a_roots)
	{
		std::set<const void*> live, nodes;
		for (auto* top : a_roots)
			ForEachUnder(*top, [&](Object& a_object) {
				nodes.insert(&a_object);
				if (a_object.geometry)
					live.insert(&a_object);
			});
		std::size_t world = 0;
		for (const auto& [geometry, structure] : a_index.structures) {
			if (!structure.world)
				continue;
			++world;
			Require(live.contains(geometry), "a geometry that left is still the world's");
			Require(structure.chain == Model::ChainOf(geometry, nullptr), "an in-world chain differs from the tree's");
		}
		Require(world == live.size(), "an in-world geometry is missing");
		for (const void* geometry : live) {
			Require(a_index.geometries.IsWorld(geometry), "an in-world geometry's record is not the world's");
			Require(a_index.PlacementShardOf(geometry).map.contains(geometry), "an in-world geometry has no placement");
		}
		std::size_t placements = 0;
		for (auto& shard : a_index.placements)
			placements += shard.map.size();
		Require(placements == live.size(), "a geometry that left has a placement");
		for (const auto& [node, bound] : a_index.boundNodes)
			Require(!bound.world || nodes.contains(node), "a node that left is still the world's");
		for (const auto& [node, record] : a_index.nodes.Copy())
			Require(!record.world || nodes.contains(node), "a node's record that left is still the world's");
		IndexReport report;
		a_index.Check(report);
		Require(report, "the index's maps differ from its structures'");
		Require(!a_index.leaves.load() && a_index.marks.empty(), "a finished leave is still noted");
	}

	void RequireEmpty(Handlers& a_handlers)
	{
		a_handlers.Prune(~std::uint64_t{ 0 }, {});
		auto& index = a_handlers.index;
		Require(index.structures.empty() && index.under.empty() && index.sorted.empty() && index.placementKeys.empty() && index.boundNodes.empty() &&
					index.boundKeys.empty() && index.boundUnder.empty() && !index.geometries.Size() && !index.properties.Size() && !index.alphas.Size() && !index.nodes.Size(),
			"the index holds something after everything left");
	}

	/** @brief The tree, its edits and what they feed. */
	struct Scene
	{
		/** @brief a_late: the leaves come at any time later, in the middle of an attach too, and only what is in the world is compared. */
		explicit Scene(std::uint32_t a_seed, bool a_late = false) :
			late(a_late), random(a_seed)
		{
			root = MakeObject();
			root->fade = true;
			walked.walks = true;
		}

		const bool late;
		std::mt19937 random;
		std::shared_ptr<Object> root;
		std::vector<std::shared_ptr<Object>> loose;   // subtrees out of the world
		std::vector<std::shared_ptr<Object>> listed;  // in the world without a parent, as a portal graph's always-render list keeps them
		std::array<int, 6> keys{};                    // owners' and shared properties' addresses
		Numbers numbers;
		Handlers handlers, walked;
		Model model;
		std::uint64_t version = 0;

		std::uint32_t Pick(std::size_t a_count) { return std::uniform_int_distribution<std::uint32_t>(0, static_cast<std::uint32_t>(a_count - 1))(random); }

		std::shared_ptr<Object> Make(int a_depth)
		{
			auto object = MakeObject();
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

		template <class Edit>
		void Feed(Edit&& a_edit)
		{
			a_edit(handlers);
			if (!late)
				a_edit(walked);
		}

		void Attach(std::shared_ptr<Object> a_child, Object& a_parent, bool a_inWorld)
		{
			a_child->parent = &a_parent;
			a_parent.children.insert(a_parent.children.begin() + Pick(a_parent.children.size() + 1), a_child);
			if (a_inWorld)
				Enter(*a_child);
		}
		void Enter(Object& a_child)
		{
			const Numbers::Hold hold(numbers);
			const auto ticket = numbers.Next();
			// A leave may run between any two steps of the attach.
			handlers.between = [&] {
				if (Pick(4) == 0)
					handlers.Run(numbers, 1 + Pick(3));
			};
			Feed([&](Handlers& a_handlers) { a_handlers.Seed(a_child, ticket); });
			handlers.between = nullptr;
			model.Seed(a_child);
			model.Walk(a_child);
		}

		std::shared_ptr<Object> Detach(Object& a_child, bool a_inWorld)
		{
			if (a_inWorld)
				Leave(a_child);
			return Unlink(a_child);
		}
		void Leave(Object& a_child)
		{
			const auto ticket = numbers.Next();
			Feed([&](Handlers& a_handlers) { a_handlers.Leave(a_child, ticket); });
			model.Leave(a_child);
		}
		static std::shared_ptr<Object> Unlink(Object& a_child)
		{
			auto child = a_child.shared_from_this();
			std::erase(a_child.parent->children, child);
			a_child.parent = nullptr;
			return child;
		}

		void KeepAndPrune()
		{
			++version;
			KeySet live;
			if (late) {
				std::vector<const void*> held;
				for (const auto& [geometry, structure] : handlers.index.structures)
					held.push_back(geometry);
				for (const void* geometry : held)
					if (Pick(3) == 0)
						handlers.Keep(geometry, version);
				if (Pick(3) == 0)
					handlers.Prune(version, live);
				return;
			}
			handlers.Run(numbers);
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
			switch (Pick(10)) {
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
				// An edit out of the world: a part leaves a loose subtree, for good or for another one. Or the subtree goes for good, and its
				// addresses are reused.
				if (!loose.empty()) {
					auto& from = loose[Pick(loose.size())];
					if (auto* child = PickNode(*from, true); child && Pick(3)) {
						auto part = Detach(*child, false);
						auto& to = loose[Pick(loose.size())];
						if (Pick(2) && !to->geometry)
							Attach(std::move(part), *PickNode(*to, false), false);
						else if (Pick(2))
							Attach(std::move(part), *PickNode(*root, false), true);
					} else
						loose.erase(loose.begin() + (&from - loose.data()));
				}
				break;
			case 7:
				// A root a list keeps drawn: it leaves its parent and stays in the world.
				if (auto* child = PickNode(*root, true)) {
					const auto ticket = numbers.Next();
					Feed([&](Handlers& a_handlers) { a_handlers.Cut(*child, ticket); });
					model.Cut(*child);
					listed.push_back(Unlink(*child));
				}
				break;
			case 8:
				// It goes back under a node, or leaves the list and the world.
				if (!listed.empty()) {
					auto child = listed.back();
					listed.pop_back();
					if (Pick(2))
						Attach(std::move(child), *PickNode(*root, false), true);
					else {
						Leave(*child);
						loose.push_back(std::move(child));
					}
				}
				break;
			default:
				KeepAndPrune();
				break;
			}
			if (late && Pick(3) == 0)
				handlers.Run(numbers, Pick(6));
			Feed([](Handlers& a_handlers) { a_handlers.released.clear(); });
		}

		void Check()
		{
			if (late && Pick(8))
				return;
			handlers.Run(numbers);
			handlers.released.clear();
			std::vector<Object*> tops{ root.get() };
			for (const auto& top : listed)
				tops.push_back(top.get());
			CheckWorld(handlers.index, tops);
			if (late)
				return;
			model.Check(handlers.index);
			IndexReport report;
			handlers.index.Compare(walked.index, report);
			Require(report, "the index differs from the one whose detaches walk the tree");
			Require(!report.leftOwners, "a left structure's references differ, and nothing clears one here");
		}
	};

	void RandomEdits(bool a_late)
	{
		for (std::uint32_t seed = 1; seed <= (a_late ? 60u : 20u); ++seed) {
			Scene scene(seed, a_late);
			for (int step = 0; step < 400; ++step) {
				scene.Step();
				scene.Check();
			}
			// Everything leaves and no kept set reads it: nothing may stay.
			while (!scene.root->children.empty())
				scene.Detach(*scene.root->children.front(), true);
			for (const auto& top : scene.listed)
				scene.Leave(*top);
			scene.Leave(*scene.root);
			scene.handlers.Run(scene.numbers);
			RequireEmpty(scene.handlers);
		}
	}

	// ---- The races of a late leave, one at a time ----

	/** @brief root - child - part - two geometries, and a third geometry under child, all in the world. */
	struct Races
	{
		int property = 0, alpha = 0, owner = 0;
		Numbers numbers;
		Handlers handlers;
		std::shared_ptr<Object> root = MakeObject(), child = MakeObject(), part = MakeObject();
		std::array<std::shared_ptr<Object>, 3> geometry;

		Races()
		{
			child->owner = &owner;
			child->fade = true;
			Put(part, child);
			for (std::size_t i = 0; i < geometry.size(); ++i) {
				geometry[i] = Geometry();
				Put(geometry[i], i < 2 ? part : child);
			}
			Put(child, root);
			Enter(*child);
			Check();
		}
		std::shared_ptr<Object> Geometry()
		{
			auto object = MakeObject();
			object->geometry = true;
			object->property = &property;
			object->alpha = &alpha;
			return object;
		}
		static void Put(const std::shared_ptr<Object>& a_child, const std::shared_ptr<Object>& a_parent)
		{
			a_child->parent = a_parent.get();
			a_parent->children.push_back(a_child);
		}
		void Enter(Object& a_child)
		{
			const Numbers::Hold hold(numbers);
			handlers.Seed(a_child, numbers.Next());
		}
		void Leave(Object& a_child)
		{
			handlers.Leave(a_child, numbers.Next());
			Scene::Unlink(a_child);
		}
		void Run() { handlers.Run(numbers); }
		void Check()
		{
			Run();
			Object* tops[]{ root.get() };
			CheckWorld(handlers.index, tops);
		}
		Index::Answer AnswerOf(const std::shared_ptr<Object>& a_object)
		{
			Index::LeftObject left;
			return handlers.index.AnswerOf(a_object.get(), left);
		}
		bool InWorld(std::size_t a_geometry) { return handlers.index.InWorld(geometry[a_geometry].get()); }
	};

	void ReattachBeforeTheLeave()
	{
		Races at;
		at.Leave(*at.child);
		Races::Put(at.child, at.root);
		at.Enter(*at.child);
		Require(at.InWorld(0), "a geometry attached again counts as away");
		at.Check();
		Require(at.handlers.work.geometries == 0 && at.handlers.work.newer >= 3, "the leave took what came back");
	}

	void ReattachWithoutAPart()
	{
		Races at;
		at.Leave(*at.child);
		// Out of the world: the index is told nothing.
		Scene::Unlink(*at.part);
		Races::Put(at.child, at.root);
		at.Enter(*at.child);
		Require(!at.InWorld(0) && at.InWorld(2), "the part that stayed out is the world's, or the rest is not");
		at.Check();
		Require(at.handlers.work.geometries == 2, "the leave did not take the part alone");
		Require(at.AnswerOf(at.geometry[0]) == Index::Answer::Left && at.AnswerOf(at.part) == Index::Answer::Left, "the part is unknown, not left");
		// The part comes back later under another parent.
		Races::Put(at.part, at.root);
		at.Enter(*at.part);
		at.Check();
	}

	void AddressReuse()
	{
		Races at;
		const void* address = at.geometry[0].get();
		at.Leave(*at.part);
		at.geometry[0].reset();
		at.geometry[1].reset();
		at.part.reset();
		// Held until the leave: a new object cannot get the address.
		std::vector<std::shared_ptr<Object>> fresh;
		for (int i = 0; i < 8; ++i)
			Require((fresh.emplace_back(at.Geometry()), fresh.back().get() != address), "an object the index holds was freed");
		at.Run();
		at.handlers.released.clear();
		std::shared_ptr<Object> again;
		for (int i = 0; i < 8 && (!again || again.get() != address); ++i)
			again = fresh.emplace_back(at.Geometry());
		Require(again.get() == address, "the test's allocator did not give the address again");
		Races::Put(again, at.child);
		at.Enter(*again);
		at.Check();
		Require(at.AnswerOf(again) == Index::Answer::Held, "the new object at an old address is not held");
	}

	void EditsInsideALeftSubtree()
	{
		Races at;
		at.Leave(*at.child);
		// The subtree is taken apart outside the world before its leave, and a piece enters elsewhere.
		Scene::Unlink(*at.geometry[0]);
		Scene::Unlink(*at.part);
		Require(!at.handlers.index.HoldsWorld(at.part.get()) && !at.handlers.index.HoldsWorld(at.geometry[0].get()), "a repeated detach would be queued");
		Races::Put(at.geometry[0], at.root);
		at.Enter(*at.geometry[0]);
		at.Check();
		Require(at.handlers.work.geometries == 2, "the leave did not take what stayed out");
		Require(!at.handlers.index.HoldsWorld(at.part.get()), "a repeated detach would be queued after the leave");
	}

	/** @brief a_step: after which step of the attach the detach and the leave come. Returns whether the attach had so many. */
	bool DetachDuringAnAttach(int a_step, bool a_leaveDuring, bool a_kept)
	{
		Races at;
		if (a_kept)
			for (const auto& geometry : at.geometry)
				at.handlers.Keep(geometry.get(), 1);
		at.Leave(*at.child);
		at.Run();
		Races::Put(at.child, at.root);
		int step = 0;
		bool left = false;
		at.handlers.between = [&] {
			if (step++ != a_step)
				return;
			at.handlers.Leave(*at.child, at.numbers.Next());
			left = true;
			if (a_leaveDuring)
				at.Run();
		};
		at.Enter(*at.child);
		at.handlers.between = nullptr;
		if (!left)
			return false;
		Scene::Unlink(*at.child);
		at.Check();
		Require(!a_leaveDuring || at.handlers.work.again == 1, "the leave did not wait for the attach to end");
		return true;
	}

	/** @brief An attach that began before the leave of the same child, and ends after it: the render finds a placement or that the object left. */
	void NoGapWhileAttaching()
	{
		Races at;
		at.Leave(*at.child);
		Races::Put(at.child, at.root);
		at.handlers.between = [&] {
			at.Run();
			for (const auto& geometry : at.geometry)
				Require(at.handlers.index.PlacementShardOf(geometry.get()).map.contains(geometry.get()) || at.handlers.index.Left(geometry.get()), "a geometry attached again has no placement for a moment");
		};
		at.Enter(*at.child);
		at.handlers.between = nullptr;
		at.Check();
	}

	/** @brief An attach numbered before a detach marks its objects back after that detach's leave: they stay left, and only a newer attach brings them back. */
	void AnOlderAttachBringsNothingBack()
	{
		Races at;
		std::optional<Numbers::Hold> hold(at.numbers);
		const auto older = at.numbers.Next();
		at.Leave(*at.child);
		at.Run();
		const void* objects[]{ at.child.get(), at.part.get(), at.geometry[0].get() };
		at.handlers.index.NoteBack(objects, older);
		for (const void* object : objects)
			Require(at.handlers.index.Left(object), "an attach older than the detach cleared what left");
		at.handlers.index.NoteBack(objects, at.numbers.Next());
		for (const void* object : objects)
			Require(!at.handlers.index.Left(object), "an attach newer than the detach did not bring an object back");
		hold.reset();
		at.Check();
	}

	/**
	* @brief At a_step of a slow attach, the node above it leaves, comes back under another reference without what the attach brings, and
	* leaves again. The first leave, done again, then finds the slow attach's geometry. The nodes above that keep the newer leave's
	* reference. Returns whether the attach had so many steps. a_late counts the runs where the first leave found the geometry.
	*/
	bool AnOlderLeaveNotesNothingOver(int a_step, int& a_late)
	{
		Races at;
		int other = 0, step = 0;
		bool left = false;
		const auto late = at.Geometry();
		Races::Put(late, at.part);
		at.handlers.between = [&] {
			if (step++ != a_step)
				return;
			at.handlers.between = nullptr;
			at.Leave(*at.child);
			at.Run();
			Scene::Unlink(*late);
			at.child->owner = &other;
			++at.handlers.now;
			Races::Put(at.child, at.root);
			at.Enter(*at.child);
			at.Leave(*at.child);
			at.Run();
			left = true;
		};
		at.Enter(*late);
		at.handlers.between = nullptr;
		if (!left)
			return false;
		at.Run();
		a_late += at.handlers.work.late == 1;
		Index::LeftObject entry;
		Require(at.handlers.index.Left(at.part.get(), &entry) && entry.owner == &other, "an older leave noted an object over a newer one");
		return true;
	}

	/** @brief At a_step of an attach, the child leaves and is attached elsewhere. The older attach ends last, with the older place. */
	bool AttachEndsAfterANewerOne(int a_step)
	{
		Races at;
		const auto other = MakeObject();
		Races::Put(other, at.root);
		at.Leave(*at.child);
		Races::Put(at.child, at.root);
		int step = 0;
		bool moved = false;
		at.handlers.between = [&] {
			if (step++ != a_step)
				return;
			at.handlers.between = nullptr;
			at.Leave(*at.child);
			Races::Put(at.child, other);
			at.Enter(*at.child);
			moved = true;
		};
		at.Enter(*at.child);
		at.handlers.between = nullptr;
		at.Check();
		return moved;
	}

	void SlowAttachHoldsNothingBack()
	{
		Races at;
		std::optional<Numbers::Hold> stuck(at.numbers);
		at.numbers.Next();
		at.Leave(*at.child);
		at.Run();
		Require(at.AnswerOf(at.geometry[0]) == Index::Answer::Left, "a leave waited for an attach elsewhere");
		Require(at.handlers.index.structures.empty() && at.handlers.index.leaves.load() == 1, "the leave is not noted for its second time");
		stuck.reset();
		at.Check();
	}

	void AttachUnderALeftNode()
	{
		Races at;
		at.Leave(*at.child);
		const void* ancestors[]{ at.part.get(), at.child.get() };
		Require(at.handlers.index.AnyAway(ancestors), "an attach under a left root would enter the world");
		Races::Put(at.child, at.root);
		at.Enter(*at.child);
		Require(!at.handlers.index.AnyAway(ancestors), "an attach under a root that came back would not enter the world");
		at.Check();
	}

	void WritersAfterTheDetach()
	{
		Races at;
		Require(at.InWorld(0), "an in-world geometry counts as away");
		at.Leave(*at.child);
		Require(!at.InWorld(0) && !at.InWorld(2), "a writer would still move a geometry that left");
		Require(at.AnswerOf(at.geometry[0]) == Index::Answer::Held, "a left geometry is unknown before its leave");
		at.Run();
		Require(at.AnswerOf(at.geometry[0]) == Index::Answer::Left && at.AnswerOf(at.child) == Index::Answer::Left, "a left object is unknown after its leave");
	}

	void NodesWithoutGeometry()
	{
		Races at;
		// The part's geometries leave one by one. The part itself stays watched, and leaves with the child.
		at.Leave(*at.geometry[0]);
		at.Leave(*at.geometry[1]);
		at.Check();
		Require(at.handlers.index.boundNodes.contains(at.part.get()), "the part is not watched");
		at.Leave(*at.child);
		at.Check();
		Require(!at.handlers.index.boundNodes.contains(at.part.get()), "a node with no geometry under it stayed");
	}

	// ---- The same on threads ----

	/** @brief Threads that each edit their own part of the world, beside one that does the leaves and the prunes. Run under a race detector too. */
	void Threads()
	{
		constexpr std::size_t kThreads = 4;
		Numbers numbers;
		Handlers handlers;
		std::array<int, 4> keys{};
		const auto root = MakeObject();
		std::array<std::shared_ptr<Object>, kThreads> tops;
		for (auto& top : tops) {
			top = MakeObject();
			top->fade = true;
			Races::Put(top, root);
		}
		std::atomic<bool> stop{ false };
		std::thread leaves([&] {
			std::uint64_t version = 0;
			while (!stop.load()) {
				handlers.Run(numbers, 3);
				handlers.released.clear();
				std::vector<const void*> held;
				{
					const std::shared_lock lock(handlers.index.structureLock);
					for (const auto& [geometry, structure] : handlers.index.structures)
						if (held.size() < 4)
							held.push_back(geometry);
				}
				for (const void* geometry : held)
					handlers.Keep(geometry, ++version);
				handlers.Prune(version, {});
				handlers.released.clear();
			}
		});
		std::vector<std::thread> threads;
		for (std::size_t t = 0; t < kThreads; ++t)
			threads.emplace_back([&, t] {
				std::mt19937 random(static_cast<std::uint32_t>(t));
				std::vector<std::shared_ptr<Object>> out;
				for (int step = 0; step < 4000; ++step) {
					auto& top = *tops[t];
					if (top.children.size() < 6 || random() % 2) {
						std::shared_ptr<Object> child;
						if (!out.empty() && random() % 2) {
							child = out.back();
							out.pop_back();
						} else {
							child = MakeObject();
							child->ordered = random() % 2 != 0;
							for (std::uint32_t i = 0, count = 1 + random() % 80; i < count; ++i) {
								auto geometry = MakeObject();
								geometry->geometry = true;
								geometry->property = &keys[random() % 3];
								geometry->alpha = &keys[3];
								Races::Put(geometry, child);
							}
						}
						Races::Put(child, tops[t]);
						const Numbers::Hold hold(numbers);
						handlers.Seed(*child, numbers.Next());
					} else {
						auto& child = *top.children[random() % top.children.size()];
						handlers.index.NoteLeave(&child, 0, false, [&] { return numbers.Next(); });
						out.push_back(Scene::Unlink(child));
						for (int look = 0; look < 4; ++look) {
							const auto& geometry = out.back()->children[random() % out.back()->children.size()];
							Index::LeftObject left;
							Require(handlers.index.AnswerOf(geometry.get(), left) != Index::Answer::Unknown, "a left geometry is unknown for a moment");
						}
						if (out.size() > 4)
							out.erase(out.begin());
					}
				}
			});
		for (auto& thread : threads)
			thread.join();
		stop.store(true);
		leaves.join();
		handlers.Run(numbers);
		Object* all[]{ root.get() };
		CheckWorld(handlers.index, all);
		for (const auto& top : tops)
			handlers.Leave(*top, numbers.Next());
		handlers.Leave(*root, numbers.Next());
		handlers.Run(numbers);
		RequireEmpty(handlers);
	}

	/** @brief Compare names what differs: without this a comparison that looks at nothing would pass. */
	void CompareFindsDifferences()
	{
		Scene one(7), two(7);
		const auto tree = one.Make(3);
		one.Attach(tree, *one.root, false);
		one.handlers.Seed(*tree, 1);
		two.handlers.Seed(*tree, 1);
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
	RandomEdits(false);
	RandomEdits(true);
	ReattachBeforeTheLeave();
	ReattachWithoutAPart();
	AddressReuse();
	EditsInsideALeftSubtree();
	for (const bool during : { false, true })
		for (const bool kept : { false, true })
			for (int step = 0; DetachDuringAnAttach(step, during, kept); ++step) {}
	NoGapWhileAttaching();
	AnOlderAttachBringsNothingBack();
	int late = 0;
	for (int step = 0; AnOlderLeaveNotesNothingOver(step, late); ++step) {}
	Require(late > 0, "no older leave found a geometry late");
	for (int step = 0; AttachEndsAfterANewerOne(step); ++step) {}
	SlowAttachHoldsNothingBack();
	AttachUnderALeftNode();
	WritersAfterTheDetach();
	NodesWithoutGeometry();
	Threads();
	CompareFindsDifferences();
	std::puts("SceneIndexTests passed");
	return 0;
}
