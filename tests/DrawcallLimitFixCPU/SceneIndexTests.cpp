// The scene index (SceneIndex.h) against a plain model, over random attaches, detaches, moves and address reuse, with the
// leaves done at once, late, in the middle of an attach and on another thread. Then each race a late leave can meet, one at a time.
// The scene here is a small tree of plain objects. The handlers below read it as ScenePublish's read the engine. Attaches are linked both
// ways: from a capture (AttachSeed.h) and by a walk of the live tree.

#include "Features/DrawcallLimitFix/Core/Gpu/AttachSeed.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTreeCheck.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <thread>

using namespace DCLF::ScenePublish;

namespace
{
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
		std::vector<std::shared_ptr<Object>> children;  // in the order of their slots
		std::uint32_t slot = 0;                         // in the engine's list, whose other slots are empty (Scene's objects)
		bool geometry = false, ordered = false, fade = false;
		const void* owner = nullptr;  // a reference's key
		~Object()
		{
			for (const auto& child : children)
				child->parent = nullptr;
		}
	};

	struct Types
	{
		using GeometryRef = Ref;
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

	/** @brief What the index and the tree read of a capture's node record. */
	struct NodeRecord
	{
		const void *key = nullptr, *parent = nullptr;
		std::uint16_t kind = 0;
		const void* userData = nullptr;
		std::uint8_t formType = 0, gate = 0;
		int formID = 0;
		bool IsActorCharacter() const { return false; }
		std::vector<const void*> children{};
	};

	/** @brief As SceneCapture::CaptureAttached: the subtree depth first, children in descending slot order. */
	void Capture(const Object& a_root, std::vector<NodeRecord>& a_out)
	{
		using namespace DCLF::SceneCapture;
		a_out.push_back({ &a_root, a_root.parent,
			static_cast<std::uint16_t>(a_root.geometry ? kKindGeometry : kKindNode | (a_root.ordered ? kKindOrdered : 0) | (a_root.fade ? kKindFadeNode : 0)), a_root.owner,
			static_cast<std::uint8_t>(a_root.owner ? 1 : 0) });
		for (auto child = a_root.children.rbegin(); child != a_root.children.rend(); ++child)
			Capture(**child, a_out);
	}

	bool g_fromCapture = true;  // which of the two links the handlers under test use

	/** @brief The handlers of ScenePublish.cpp, over the test's objects. */
	struct Handlers
	{
		bool walks = false;  // detaches walk the tree and take it out at once (the check's handlers) instead of leaving it to LeaveSlice
		Index index{ true };
		std::vector<Ref> released;
		std::uint64_t now = 0;
		Index::LeaveRun run;
		Index::LeaveWork work;
		std::function<void()> between;  // called between the steps of an attach

		void Between()
		{
			if (between)
				between();
		}

		static Structure Walk(const Object& a_geometry, const Object* a_detaching)
		{
			Structure out;
			if (&a_geometry == a_detaching)
				return out;
			for (const Object* node = a_geometry.parent; node; node = node == a_detaching ? nullptr : node->parent) {
				out.chain.push_back(node);
				if (!out.ordered && node->ordered)
					out.ordered = node;
				if (node->fade)
					out.fadeNodes.emplace_back(node, kNotFound);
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

		/** @brief An in-world attach numbered a_ticket. */
		void Attach(Object& a_root, std::uint64_t a_ticket)
		{
			if (walks || !g_fromCapture)
				LinkLive(a_root, a_ticket);
			else
				LinkCaptured(a_root, a_ticket);
		}

		/** @brief ScenePublish's engine reads for an install, with the test's step between any two. */
		struct Reads
		{
			Handlers& handlers;

			static const Object& At(const void* a_object) { return *static_cast<const Object*>(a_object); }
			template <class Visit>
			void Above(const void* a_root, Visit&& a_visit)
			{
				handlers.Between();
				for (const Object* at = At(a_root).parent; at; at = at->parent)
					a_visit(AboveNode{ at, at->ordered, at->fade });
				handlers.Between();
			}
			Ref Reference(const void* a_geometry)
			{
				handlers.Between();
				return { const_cast<Object&>(At(a_geometry)).shared_from_this() };
			}
			void Ordinals(const void* a_node, Index::Ordinals& a_out)
			{
				std::set<const Object*> node{ &At(a_node) };
				a_out = std::move(OrdinalsOf(node, nullptr).front().second);
				handlers.Between();
			}
		};

		void LinkCaptured(Object& a_root, std::uint64_t a_ticket)
		{
			std::vector<NodeRecord> capture;
			Capture(a_root, capture);
			Between();
			auto prepared = PrepareAttach<Types>(capture, 64);
			Require(prepared.has_value(), "a capture was refused");
			Require(prepared->geometries.size() == static_cast<std::size_t>(std::ranges::count_if(capture, [](const auto& a_record) { return (a_record.kind & DCLF::SceneCapture::kKindGeometry) != 0; })), "a capture lost geometries");
			InstallAttach(index, *prepared, a_ticket, Reads{ *this });
			Between();
		}

		void LinkLive(Object& a_root, std::uint64_t a_ticket)
		{
			std::vector<const void*> objects;
			ForEachUnder(a_root, [&](Object& a_object) { objects.push_back(&a_object); });
			index.NoteReturning(objects, a_ticket);
			Between();
			std::vector<Index::Walked> walked;
			std::set<const Object*> sortNodes;
			ForEachUnder(a_root, [&](Object& a_object) {
				if (!a_object.geometry)
					return;
				auto& at = walked.emplace_back();
				at.geometry = &a_object;
				at.structure = Walk(a_object, nullptr);
				at.structure.geometry = { a_object.shared_from_this() };
				SortNodes(at.structure, sortNodes);
				Between();
			});
			index.LinkWalked(walked, OrdinalsOf(sortNodes, nullptr), a_ticket);
			Between();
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
			std::vector<const void*> geometries;
			ForEachUnder(a_root, [&](Object& a_object) {
				if (a_object.geometry)
					geometries.push_back(&a_object);
			});
			index.Leave(geometries, a_ticket, Release());
		}

		/** @brief a_root leaves its parent and stays in the world. */
		void Cut(Object& a_root, std::uint64_t a_ticket)
		{
			if (walks) {
				WalkAgain(a_root);
				return;
			}
			index.Cut(&a_root);
			index.NoteLeave(&a_root, now, true, [&] { return a_ticket; });
		}

		/** @brief The chains of the structures under a_root, as the tree has them up to a_root. */
		void WalkAgain(Object& a_root)
		{
			std::set<const Object*> sortNodes;
			std::vector<Index::Walked> walked;
			{
				const std::shared_lock lock(index.structureLock);
				const auto walk = [&](const void* a_geometry) {
					const auto it = index.structures.find(a_geometry);
					if (it == index.structures.end())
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
			index.LinkAgain(walked, OrdinalsOf(sortNodes, &a_root));
		}

		/** @brief Up to a_slices slices of the late leaves. False when none is left to do now. */
		bool Run(Numbers& a_numbers, std::size_t a_slices = ~std::size_t{ 0 })
		{
			for (; a_slices; --a_slices)
				if (index.LeaveSlice(run, [&] { return a_numbers.Floor(); }, ~std::uint64_t{ 0 }, Release(), work) != Index::LeaveState::More)
					return false;
			return true;
		}
	};

	/** @brief What the index should hold, kept the plain way. */
	struct Model
	{
		std::map<const void*, std::vector<const void*>> chains;  // by geometry

		static std::vector<const void*> ChainOf(const void* a_geometry, const Object* a_top)
		{
			std::vector<const void*> chain;
			for (const auto* at = static_cast<const Object*>(a_geometry); at != a_top && at->parent; at = at->parent)
				chain.push_back(at->parent);
			return chain;
		}
		/** @brief The geometries of a_child's end their chains at it. */
		void Cut(Object& a_child)
		{
			ForEachUnder(a_child, [&](Object& a_object) {
				if (a_object.geometry)
					chains[&a_object] = ChainOf(&a_object, &a_child);
			});
		}
		void Attach(Object& a_root)
		{
			ForEachUnder(a_root, [&](Object& a_object) {
				if (a_object.geometry)
					chains[&a_object] = ChainOf(&a_object, nullptr);
			});
		}
		void Leave(Object& a_root)
		{
			ForEachUnder(a_root, [&](Object& a_object) { chains.erase(&a_object); });
		}

		void Check(Index& a_index) const
		{
			Require(a_index.structures.size() == chains.size(), "the index holds other geometries than the model");
			for (const auto& [geometry, chain] : chains) {
				const auto it = a_index.structures.find(geometry);
				Require(it != a_index.structures.end(), "a geometry of the model is missing");
				Require(it->second.chain == chain, "a chain differs from the model's");
			}
		}
	};

	/** @brief a_index has the live geometries under a_roots, with their chains, and nothing else. */
	void CheckWorld(Index& a_index, std::span<Object* const> a_roots)
	{
		std::size_t live = 0;
		for (auto* top : a_roots)
			ForEachUnder(*top, [&](Object& a_object) {
				if (!a_object.geometry)
					return;
				++live;
				const auto it = a_index.structures.find(&a_object);
				Require(it != a_index.structures.end(), "an in-world geometry is missing");
				Require(it->second.chain == Model::ChainOf(&a_object, nullptr), "an in-world chain differs from the tree's");
			});
		Require(a_index.structures.size() == live, "a geometry that left is still the world's");
		IndexReport report;
		a_index.Check(report);
		Require(report, "the index's maps differ from its structures'");
		Require(!a_index.leaves.load() && a_index.marks.empty(), "a finished leave is still noted");
	}

	void RequireEmpty(Handlers& a_handlers)
	{
		auto& index = a_handlers.index;
		Require(index.structures.empty() && index.under.empty() && index.sorted.empty(), "the index holds something after everything left");
	}

	/** @brief The scene tree over the test's objects: ScenePublish's hooks send it their messages, and its lane has them in any order. */
	struct Tree
	{
		struct Types
		{
			using Ref = std::shared_ptr<Object>;
			static constexpr std::size_t kObjectBuckets = 64, kReferenceBuckets = 4;
			static constexpr std::uint64_t kKeptFor = 3, kRound = 1;  // calls of Take
			static Ref Hold(const void* a_key) { return const_cast<Object*>(static_cast<const Object*>(a_key))->shared_from_this(); }
			static bool OnlyHolder(const Ref& a_ref) { return a_ref.use_count() == 1; }
		};
		struct Sent
		{
			DCLF::ScenePublish::TreeMessage message;
			std::vector<std::shared_ptr<Object>> pins;
		};
		static constexpr char kWorld = 1, kListed = 2;

		DCLF::ScenePublish::SceneTree<Types> tree;
		std::vector<Sent> sent;
		std::uint64_t taken = 0;

		Tree()
		{
			tree.AddRoot(&kWorld);
			tree.AddRoot(&kListed);
		}
		void Attached(Object& a_root, const void* a_parent, std::uint64_t a_number)
		{
			std::vector<NodeRecord> records;
			Capture(a_root, records);
			auto& to = sent.emplace_back();
			for (std::uint32_t at = 0; at < records.size(); ++at) {
				auto& object = *const_cast<Object*>(static_cast<const Object*>(records[at].key));
				to.pins.push_back(object.shared_from_this());
				for (const auto& child : object.children) {
					records[at].children.resize(child->slot + 1);
					records[at].children.back() = child.get();
				}
			}
			Require(TreeObjectsOf(records, std::vector<DCLF::ScenePublish::TreeGate>{}, [](const void*, int) { return false; }, to.message.objects), "the tree refused a capture");
			to.message.number = a_number;
			to.message.root = &a_root;
			to.message.parent = a_parent;
			to.message.slot = a_root.slot;
		}
		void Ends(DCLF::ScenePublish::TreeMessage::Kind a_kind, const Object& a_root, const void* a_parent, std::uint64_t a_number)
		{
			auto& to = sent.emplace_back().message;
			to.kind = a_kind;
			to.number = a_number;
			to.root = &a_root;
			to.parent = a_parent;
		}
		/** @brief a_count of the messages, any of them. */
		void Take(std::size_t a_count, std::mt19937& a_random)
		{
			std::ranges::shuffle(sent, a_random);
			for (; a_count && !sent.empty(); --a_count, sent.pop_back())
				tree.Apply(sent.back().message);
			std::uint64_t floor = ~std::uint64_t{ 0 };
			for (const auto& waiting : sent)
				floor = (std::min)(floor, waiting.message.number);
			for (++taken; !tree.Collect(floor, 3, taken);) {}
			tree.Publish([](Types::Ref&&) {});
		}
	};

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
			messages.Attached(*root, &Tree::kWorld, numbers.Next());
		}

		const bool late;
		std::mt19937 random;
		std::shared_ptr<Object> root;
		std::vector<std::shared_ptr<Object>> loose;   // subtrees out of the world
		std::vector<std::shared_ptr<Object>> listed;  // in the world without a parent, as a portal graph's always-render list keeps them
		std::array<int, 4> keys{};                    // owners' addresses
		Numbers numbers;
		Handlers handlers, walked;
		Tree messages;
		Model model;

		std::uint32_t Pick(std::size_t a_count) { return std::uniform_int_distribution<std::uint32_t>(0, static_cast<std::uint32_t>(a_count - 1))(random); }

		std::shared_ptr<Object> Make(int a_depth)
		{
			auto object = MakeObject();
			object->geometry = a_depth == 0 || Pick(4) == 0;
			if (Pick(5) == 0)
				object->owner = &keys[Pick(4)];
			if (object->geometry)
				return object;
			object->ordered = Pick(6) == 0;
			object->fade = Pick(4) == 0;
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
			std::vector<std::uint32_t> empty;
			for (std::uint32_t slot = 0; slot < (a_parent.children.empty() ? 0 : a_parent.children.back()->slot) + 3; ++slot)
				if (std::ranges::find(a_parent.children, slot, [](const auto& a_other) { return a_other->slot; }) == a_parent.children.end())
					empty.push_back(slot);
			a_child->slot = empty[Pick(empty.size())];
			a_parent.children.insert(std::ranges::find_if(a_parent.children, [&](const auto& a_other) { return a_other->slot > a_child->slot; }), a_child);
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
			Feed([&](Handlers& a_handlers) { a_handlers.Attach(a_child, ticket); });
			handlers.between = nullptr;
			messages.Attached(a_child, a_child.parent, ticket);
			model.Attach(a_child);
		}

		std::shared_ptr<Object> Detach(Object& a_child, bool a_inWorld)
		{
			if (a_inWorld)
				Leave(a_child);
			else
				messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Leaving, a_child, nullptr, numbers.Next());
			return PartWith(a_child);
		}
		void Leave(Object& a_child)
		{
			const auto ticket = numbers.Next();
			Feed([&](Handlers& a_handlers) { a_handlers.Leave(a_child, ticket); });
			messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Leaving, a_child, nullptr, ticket);
			model.Leave(a_child);
		}
		/** @brief Unlink, and the hook after it. */
		std::shared_ptr<Object> PartWith(Object& a_child)
		{
			const auto* parent = a_child.parent;
			auto child = Unlink(a_child);
			messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Left, a_child, parent, numbers.Next());
			return child;
		}
		static std::shared_ptr<Object> Unlink(Object& a_child)
		{
			auto child = a_child.shared_from_this();
			std::erase(a_child.parent->children, child);
			a_child.parent = nullptr;
			return child;
		}

		void Step()
		{
			switch (Pick(9)) {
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
					messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Leaving, *child, &Tree::kListed, ticket);
					model.Cut(*child);
					listed.push_back(PartWith(*child));
				}
				break;
			default:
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
			}
			if (late && Pick(3) == 0)
				handlers.Run(numbers, Pick(6));
			if (Pick(2))
				messages.Take(Pick(6), random);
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
			messages.Take(messages.sent.size(), random);
			IndexReport tree;
			CompareTree(handlers.index, *messages.tree.Read(), 64, 0, tree);
			Require(tree, "the tree differs from the index");
			if (late)
				return;
			model.Check(handlers.index);
			IndexReport report;
			handlers.index.Compare(walked.index, report);
			Require(report, "the index differs from the one whose detaches walk the tree");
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
			// Everything leaves: nothing may stay.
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
		Numbers numbers;
		Handlers handlers;
		std::shared_ptr<Object> root = MakeObject(), child = MakeObject(), part = MakeObject();
		std::array<std::shared_ptr<Object>, 3> geometry;

		Races()
		{
			child->fade = true;
			part->ordered = true;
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
			handlers.Attach(a_child, numbers.Next());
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
		bool Holds(const std::shared_ptr<Object>& a_object) { return handlers.index.Holds(a_object.get()); }
		/** @brief Held, and no detach waits to take it out. */
		bool InWorld(std::size_t a_geometry) { return handlers.index.HoldsWorld(geometry[a_geometry].get()); }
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
		Require(!at.Holds(at.geometry[0]) && !at.Holds(at.part), "the part is still held");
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
		Require(at.Holds(again), "the new object at an old address is not held");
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
	bool DetachDuringAnAttach(int a_step, bool a_leaveDuring)
	{
		Races at;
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

	/** @brief At a_step of a slow attach, the node above it leaves. The leave, done again after the attach, takes what that brought. Whether it had so many steps. */
	bool ALeaveTakesWhatCameLate(int a_step, int& a_late)
	{
		Races at;
		int step = 0;
		bool left = false;
		const auto late = at.Geometry();
		Races::Put(late, at.part);
		at.handlers.between = [&] {
			if (step++ != a_step)
				return;
			at.handlers.between = nullptr;
			at.Leave(*at.child);
			at.Run();
			left = true;
		};
		at.Enter(*late);
		at.handlers.between = nullptr;
		if (!left)
			return false;
		at.Check();
		a_late += at.handlers.work.late == 1;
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
		Require(!at.Holds(at.geometry[0]), "a leave waited for an attach elsewhere");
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

	/** @brief At a_step of an attach, a second one puts geometries under the first one's ordered node. The ordinals are the live ones at the end. */
	bool AttachUnderAnAttach(int a_step)
	{
		Races at;
		const auto fresh = MakeObject();
		fresh->ordered = fresh->fade = true;
		std::vector<std::shared_ptr<Object>> geometries{ at.Geometry(), at.Geometry(), at.Geometry() };
		for (const auto& geometry : geometries)
			Races::Put(geometry, fresh);
		Races::Put(fresh, at.child);
		int step = 0;
		bool attached = false;
		at.handlers.between = [&] {
			if (step++ != a_step)
				return;
			at.handlers.between = nullptr;
			const auto first = at.Geometry();
			first->parent = fresh.get();
			fresh->children.insert(fresh->children.begin(), first);
			geometries.push_back(first);
			at.Enter(*first);
			attached = true;
		};
		at.Enter(*fresh);
		at.handlers.between = nullptr;
		std::set<const Object*> node{ fresh.get() };
		const auto live = Handlers::OrdinalsOf(node, nullptr);
		for (const auto& geometry : geometries) {
			const auto& structure = at.handlers.index.structures.at(geometry.get());
			const auto ordinal = live.front().second.at(geometry.get());
			Require(structure.orderedIndex == ordinal && structure.fadeNodes.front().second == ordinal, "an ordinal is behind a newer attach");
		}
		at.Check();
		return attached;
	}

	/** @brief A list that is no walk of one subtree is refused, and so is one deeper than the caller's chains. */
	void RefusedCaptures()
	{
		const auto prepare = [](const std::vector<NodeRecord>& a_capture, std::size_t a_depth) {
			return PrepareAttach<Types>(a_capture, a_depth).has_value();
		};
		Races at;
		std::vector<NodeRecord> capture;
		Require(!prepare(capture, 64), "an empty capture was taken");
		Capture(*at.child, capture);
		Require(prepare(capture, 64) && prepare(capture, 3) && !prepare(capture, 2), "a depth was not told");
		auto torn = capture;
		torn.back().parent = &at;
		Require(!prepare(torn, 64), "a record with another parent was taken");
	}

	/**
	* @brief An attach that moves the ordinals of geometries a composition is halfway through: those composed before it keep the old ones for
	* that composition, and it leaves their keys for the next, which has them all right.
	*/
	void LinkBetweenTwoSlices()
	{
		Handlers handlers;
		const auto root = MakeObject(), sort = MakeObject();
		sort->ordered = true;
		const auto geometry = [&] {
			auto object = MakeObject();
			object->geometry = true;
			return object;
		};
		constexpr std::size_t kCount = Index::kSortSlice * 2 + 3;
		std::vector<std::shared_ptr<Object>> entries;
		for (std::size_t i = 0; i < kCount; ++i)
			Races::Put(entries.emplace_back(geometry()), sort);
		Races::Put(sort, root);
		handlers.Attach(*root, 1);
		const auto first = geometry();  // before its siblings, so each of them moves up by one
		std::vector<std::uint32_t> composed(kCount, kNotFound);
		const auto compose = [&](const std::vector<std::size_t>& a_entries, std::size_t a_attachAt) {
			handlers.index.ForSortPlaces(
				0, a_entries.size(),
				[&](std::size_t a_at) -> const void* {
					if (a_at == a_attachAt) {
						first->parent = sort.get();
						sort->children.insert(sort->children.begin(), first);
						handlers.Attach(*first, 2);
					}
					return entries[a_entries[a_at]].get();
				},
				[&](std::size_t a_at, const Index::SortPlace& a_place) {
					Require(a_place.held && a_place.ordered == sort.get(), "a composition did not find a structure");
					composed[a_entries[a_at]] = a_place.orderedIndex;
				});
		};
		const auto drain = [&] {
			const std::unique_lock lock(handlers.index.structureLock);
			return std::exchange(handlers.index.structureDirty, {});
		};
		drain();
		std::vector<std::size_t> all(kCount);
		std::iota(all.begin(), all.end(), std::size_t{ 0 });
		compose(all, Index::kSortSlice);
		for (std::size_t i = 0; i < kCount; ++i)
			Require(composed[i] == i + (i < Index::kSortSlice ? 0 : 1), "the attach did not come between the two slices");
		std::vector<std::size_t> again;
		for (const void* key : drain())
			if (const auto it = std::ranges::find(entries, key, [](const auto& a_entry) -> const void* { return a_entry.get(); }); it != entries.end())
				again.push_back(static_cast<std::size_t>(it - entries.begin()));
		compose(again, kNotFound);
		for (std::size_t i = 0; i < kCount; ++i)
			Require(composed[i] == i + 1, "an entry composed before an attach kept its old ordinal");
	}

	// ---- The same on threads ----

	/** @brief Threads that each edit their own part of the world, beside one that does the leaves. Run under a race detector too. */
	void Threads()
	{
		constexpr std::size_t kThreads = 4;
		Numbers numbers;
		Handlers handlers;
		const auto root = MakeObject();
		std::array<std::shared_ptr<Object>, kThreads> tops;
		for (auto& top : tops) {
			top = MakeObject();
			top->fade = true;
			Races::Put(top, root);
		}
		std::atomic<bool> stop{ false };
		std::thread leaves([&] {
			while (!stop.load()) {
				handlers.Run(numbers, 3);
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
								Races::Put(geometry, child);
							}
						}
						Races::Put(child, tops[t]);
						const Numbers::Hold hold(numbers);
						handlers.Attach(*child, numbers.Next());
					} else {
						auto& child = *top.children[random() % top.children.size()];
						handlers.index.NoteLeave(&child, 0, false, [&] { return numbers.Next(); });
						out.push_back(Scene::Unlink(child));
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
		one.handlers.Attach(*tree, 1);
		two.handlers.Attach(*tree, 1);
		IndexReport same;
		one.handlers.index.Compare(two.handlers.index, same);
		Require(same, "two indexes fed alike differ");
		auto& structure = two.handlers.index.structures.begin()->second;
		structure.chain.pop_back();
		IndexReport differs;
		one.handlers.index.Compare(two.handlers.index, differs);
		const auto names = [&](const char* a_kind) { return std::ranges::find(differs.kinds, a_kind, &IndexReport::Kind::name) != differs.kinds.end(); };
		Require(names("structure: chain"), "a difference was not reported");
		IndexReport self;
		two.handlers.index.Check(self);
		Require(self.Differences() != 0, "an index that differs from its own structures passed");
	}

	/** @brief Each thing the tree is compared in is reported when it differs. */
	void CompareTreeFindsDifferences()
	{
		// world - node with an owner, ordered, fading - geometry with an owner, and a second geometry
		Scene scene(1);
		const auto node = MakeObject(), one = MakeObject(), two = MakeObject();
		one->geometry = two->geometry = true;
		node->owner = &scene.keys[0];
		one->owner = &scene.keys[1];
		node->ordered = node->fade = true;
		for (const auto& child : { one, two }) {
			child->parent = node.get();
			child->slot = static_cast<std::uint32_t>(node->children.size());
			node->children.push_back(child);
		}
		scene.Attach(node, *scene.root, true);
		const auto differs = [&](const char* a_kind, auto&& a_change) {
			auto& index = scene.handlers.index;
			auto& structure = index.structures.at(one.get());
			const auto kept = structure;
			const auto sorted = index.sorted;
			a_change(structure, index);
			scene.messages.Take(scene.messages.sent.size(), scene.random);
			IndexReport report;
			CompareTree(index, *scene.messages.tree.Read(), 64, 0, report);
			index.structures[one.get()] = kept;
			index.sorted = sorted;
			if (a_kind ? std::ranges::find(report.kinds, a_kind, &IndexReport::Kind::name) != report.kinds.end() : !report.Differences())
				return;
			Require(report, "the tree's report has other differences");
			Require(false, a_kind);
		};
		differs(nullptr, [](auto&, auto&) {});
		differs("tree: chain", [](auto& a_structure, auto&) { a_structure.chain.pop_back(); });
		differs("tree: ordered node", [](auto& a_structure, auto&) { a_structure.ordered = nullptr; });
		differs("tree: fade nodes", [](auto& a_structure, auto&) { a_structure.fadeNodes.pop_back(); });
		differs("tree: order under a sort node", [](auto& a_structure, auto&) { a_structure.orderedIndex += 2; });
		differs("tree: only there in the world", [&](auto&, auto& a_index) { a_index.structures.erase(one.get()); });
		// What the tree alone lacks.
		scene.messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Leaving, *one, nullptr, scene.numbers.Next());
		scene.messages.Ends(DCLF::ScenePublish::TreeMessage::Kind::Leaving, *node, nullptr, scene.numbers.Next());
		differs("tree: not in the world", [](auto&, auto&) {});
		scene.messages.Attached(*node, scene.root.get(), scene.numbers.Next());
		differs(nullptr, [](auto&, auto&) {});
	}

}

int main()
{
	for (const bool captured : { true, false }) {
		g_fromCapture = captured;
		RandomEdits(false);
		RandomEdits(true);
		ReattachBeforeTheLeave();
		ReattachWithoutAPart();
		AddressReuse();
		EditsInsideALeftSubtree();
		for (const bool during : { false, true })
			for (int step = 0; DetachDuringAnAttach(step, during); ++step) {}
		int late = 0;
		for (int step = 0; ALeaveTakesWhatCameLate(step, late); ++step) {}
		Require(late > 0, "no leave found a geometry late");
		for (int step = 0; AttachEndsAfterANewerOne(step); ++step) {}
		SlowAttachHoldsNothingBack();
		AttachUnderALeftNode();
		LinkBetweenTwoSlices();
		Threads();
	}
	g_fromCapture = true;
	for (int step = 0; AttachUnderAnAttach(step); ++step) {}
	RefusedCaptures();
	CompareFindsDifferences();
	CompareTreeFindsDifferences();
	std::puts("SceneIndexTests passed");
	return 0;
}
