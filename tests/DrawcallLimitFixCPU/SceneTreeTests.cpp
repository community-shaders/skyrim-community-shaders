// Whatever order the hooks' messages arrive in, the tree ends as a small engine's graph.
#include "Check.h"
#include "PlainScene.h"
#include "SceneRenderer/Gpu/SceneTree.h"

#include <functional>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace
{
	using namespace SceneRenderer;
	using namespace SceneRenderer::ScenePublish;

	struct Types
	{
		// Counts itself, so that a reference lost or let go twice shows.
		struct Ref
		{
			const void* key = nullptr;
			Ref() = default;
			explicit Ref(const void* a_key) :
				key(a_key) { ++held[key]; }
			Ref(Ref&& a_other) noexcept :
				key(std::exchange(a_other.key, nullptr)) {}
			Ref& operator=(Ref&& a_other) noexcept
			{
				std::swap(key, a_other.key);
				return *this;
			}
			~Ref()
			{
				if (key)
					--held[key];
			}
			static inline std::map<const void*, int> held;
		};
		static constexpr std::size_t kObjectBuckets = 4, kReferenceBuckets = 2;
		static constexpr std::uint64_t kKeptFor = 60, kRound = 1;
		static Ref Hold(const void* a_key) { return Ref(a_key); }
	};
	using Tree = SceneTree<Types>;

	int g_listed, g_reference[8];
	const void* const kListed = &g_listed;

	/** @brief The engine's graph and its hooks. An odd object is a geometry. */
	struct Engine
	{
		struct Object
		{
			Object* parent = nullptr;
			std::vector<Object*> slots;
			const void* reference = nullptr;
			bool geometry = false;
			bool listed = false;
			std::uint16_t kind = 0;
		};
		std::vector<std::unique_ptr<Object>> objects;
		std::uint64_t number = 0;
		std::vector<TreeMessage> sent;

		explicit Engine(int a_count)
		{
			for (int n = 0; n < a_count; ++n) {
				objects.push_back(std::make_unique<Object>());
				objects.back()->geometry = n % 2;
				objects.back()->kind = n % 2      ? SceneCapture::kKindGeometry :
				                       n % 4 == 2 ? SceneCapture::kKindNode | SceneCapture::kKindFadeNode :
				                       n % 8 == 4 ? SceneCapture::kKindNode | SceneCapture::kKindOrdered :
				                                    SceneCapture::kKindNode;
			}
			Send(World());  // captured before anything is under it
		}
		Object& World() { return *objects.front(); }
		static bool Under(const Object* a_object, const Object* a_above)
		{
			for (; a_object; a_object = a_object->parent)
				if (a_object == a_above)
					return true;
			return false;
		}
		bool InWorld(const Object& a_object)
		{
			const Object* top = &a_object;
			while (top->parent)
				top = top->parent;
			return top == &World() || top->listed;
		}
		static std::uint32_t SlotOf(const Object& a_object)
		{
			if (a_object.parent)
				for (std::uint32_t n = 0; n < a_object.parent->slots.size(); ++n)
					if (a_object.parent->slots[n] == &a_object)
						return n;
			return 0;
		}
		/** @brief Captures a_root's subtree as it is now, numbered a_number (now when 0). */
		void Send(Object& a_root, std::uint64_t a_number = 0)
		{
			TreeMessage message;
			message.number = a_number ? a_number : ++number;
			message.root = &a_root;
			message.parent = a_root.parent ? static_cast<const void*>(a_root.parent) : kListed;
			message.slot = SlotOf(a_root);
			Capture(a_root, 0, message.objects);
			sent.push_back(std::move(message));
		}
		static void Capture(const Object& a_object, std::uint32_t a_parent, std::vector<TreeObject>& a_out)
		{
			const auto at = static_cast<std::uint32_t>(a_out.size());
			TreeObject object;
			object.key = &a_object;
			object.parent = a_parent;
			object.slot = SlotOf(a_object);
			object.reference = a_object.reference;
			object.kind = a_object.kind;
			a_out.push_back(object);
			for (const auto* child : a_object.slots)
				if (child)
					Capture(*child, at, a_out);
		}
		using Between = std::function<void()>;
		/** @brief Another thread runs a_during between Leaving's number and the engine's change, and a_after between that and Left's. */
		void Detach(Object& a_object, const Between& a_during = {}, const Between& a_after = {})
		{
			Object* const parent = a_object.parent;
			TreeMessage leaving;
			leaving.kind = TreeMessage::Kind::Leaving;
			leaving.number = ++number;
			leaving.root = &a_object;
			leaving.parent = a_object.listed && InWorld(a_object) ? kListed : nullptr;
			sent.push_back(std::move(leaving));
			if (a_during)
				a_during();
			parent->slots[SlotOf(a_object)] = nullptr;
			a_object.parent = nullptr;
			if (a_after)
				a_after();
			TreeMessage left;
			left.kind = TreeMessage::Kind::Left;
			left.number = ++number;
			left.root = &a_object;
			left.parent = parent;
			sent.push_back(std::move(left));
			// Out of the world under the parent nothing captured it.
			if (a_object.listed && !a_object.parent)
				Send(a_object);
		}
		/** @brief The hook sends only what it finds in the world. */
		void Attach(Object& a_object, Object& a_parent, const Between& a_before = {})
		{
			if (a_object.parent)
				Detach(a_object);
			const auto hole = std::ranges::find(a_parent.slots, nullptr);
			(hole == a_parent.slots.end() ? a_parent.slots.emplace_back() : *hole) = &a_object;
			a_object.parent = &a_parent;
			const auto ticket = ++number;
			if (a_before)
				a_before();
			if (a_object.parent && InWorld(a_object))
				Send(a_object, ticket);
		}
		/** @brief The engine closes the gaps in a child list. Another thread runs a_after before the hook. */
		void Compact(Object& a_object, const Between& a_after = {})
		{
			if (!std::erase(a_object.slots, nullptr))
				return;
			if (a_after)
				a_after();
			if (!InWorld(a_object))
				return;
			TreeMessage message;
			message.kind = TreeMessage::Kind::Slots;
			message.number = ++number;
			message.root = message.parent = &a_object;
			for (std::uint32_t slot = 0; slot < a_object.slots.size(); ++slot)
				if (a_object.slots[slot])
					message.objects.push_back({ .key = a_object.slots[slot], .slot = slot });
			sent.push_back(std::move(message));
		}
		void List(Object& a_object, bool a_listed)
		{
			a_object.listed = a_listed;
			if (a_object.parent)
				return;
			if (a_listed) {
				Send(a_object);
				return;
			}
			TreeMessage leaving;
			leaving.kind = TreeMessage::Kind::Leaving;
			leaving.number = ++number;
			leaving.root = &a_object;
			sent.push_back(std::move(leaving));
		}
	};

	/** @brief By each object's own way up. */
	std::set<const void*> MembersByWalk(const Tree::Version& a_version, const void* a_reference)
	{
		std::set<const void*> members;
		for (std::uint32_t at = 0; at < a_version.entries.Size(); ++at) {
			const auto& entry = a_version.entries[at];
			if (!entry.key || !a_version.Kept(entry))
				continue;
			bool answers = entry.reference == a_reference;
			a_version.Above(entry, 1000, [&](const Tree::Entry& a_above) { answers |= a_above.reference == a_reference; });
			if (answers)
				members.insert(entry.key);
		}
		return members;
	}

	/** @brief Links both ways, no cycle, and member lists that are the graph's. */
	void CheckWhole(const Tree::Version& a_version)
	{
		const auto size = a_version.entries.Size();
		for (std::uint32_t at = 0; at < size; ++at) {
			const auto& entry = a_version.entries[at];
			if (!entry.key)
				continue;
			Require(a_version.entries.Find(entry.key) == at, "an entry isn't found by its key");
			std::uint32_t up = entry.parent;
			for (std::uint32_t n = 0; up != kNoEntry; ++n, up = a_version.entries[up].parent)
				Require(n < size, "a cycle");
			for (auto child = entry.child; child != kNoEntry; child = a_version.entries[child].next)
				Require(a_version.entries[child].parent == at, "a child has another parent");
		}
		for (const auto& reference : g_reference) {
			const auto* row = a_version.MembersOf(&reference);
			const auto expected = MembersByWalk(a_version, &reference);
			std::set<const void*> members;
			for (std::uint32_t n = 0; row && n < row->count; ++n)
				members.insert(a_version.entries[row->members[n]].key);
			Require(members == expected && (!row || row->count == expected.size()), "a reference's members aren't the geometries and the watched objects under it");
		}
	}

	void CheckEqual(const Tree::Version& a_version, Engine& a_engine)
	{
		std::size_t world = 0;
		for (const auto& object : a_engine.objects) {
			const auto* entry = a_version.Find(object.get());
			const bool inWorld = a_engine.InWorld(*object);
			Require(inWorld == (entry && a_version.InWorld(*entry)), "the world isn't the engine's");
			if (!inWorld)
				continue;
			++world;
			std::vector<const void*> above, expected;
			a_version.Above(*entry, 1000, [&](const Tree::Entry& a_above) { above.push_back(a_above.key); });
			for (const auto* at = object->parent; at; at = at->parent)
				expected.push_back(at);
			Require(above == expected, "a chain isn't the engine's");
			Require(entry->reference == object->reference, "a reference isn't the engine's");
			Require(entry->slot == Engine::SlotOf(*object), "a slot isn't the engine's");
			std::vector<const void*> order, slots;
			a_version.Under(*entry, [&](const Tree::Entry& a_under) { order.push_back(a_under.key); });
			const std::function<void(const Engine::Object&)> walk = [&](const Engine::Object& a_object) {
				slots.push_back(&a_object);
				for (const auto* child : a_object.slots)
					if (child)
						walk(*child);
			};
			walk(*object);
			Require(order == slots, "what is under an object isn't the engine's, in its order");
		}
		Require(a_version.entries.Size() >= world, "entries");
	}

	/** @brief The tree as the lane has it, beside the plain scene. */
	struct Delivery
	{
		Tree tree;
		PlainScene plain;
		std::map<const void*, SortPlace> places;
		const std::vector<TreeMessage>& sent;
		std::set<std::uint64_t> waiting;  // what gives a parent
		std::set<std::uint64_t> ends;
		std::uint64_t now = 0;

		explicit Delivery(const Engine& a_engine) :
			sent(a_engine.sent)
		{
			AddRoot(kListed);
			for (const auto& message : sent)
				if (message.kind != TreeMessage::Kind::Left && message.parent)
					waiting.insert(message.number);
				else
					ends.insert(message.number);
		}
		void AddRoot(const void* a_key)
		{
			tree.AddRoot(a_key);
			plain.AddRoot(a_key);
		}
		std::uint64_t Floor() const { return waiting.empty() ? ~0ull : *waiting.begin(); }
		/** @brief False when it is too early to compare. */
		bool Compare()
		{
			tree.Last().SortPlaces(tree.TakeMoved(), [&](const void* a_geometry, const SortPlace& a_place) { places[a_geometry] = a_place; });
			// A thread sends a detach's first message before its second.
			for (std::size_t n = 0; n < sent.size(); ++n)
				if (sent[n].kind == TreeMessage::Kind::Left && !ends.contains(sent[n].number)) {
					auto leaving = n;
					while (sent[--leaving].kind != TreeMessage::Kind::Leaving || sent[leaving].root != sent[n].root) {}
					if (ends.contains(sent[leaving].number) || waiting.contains(sent[leaving].number))
						return false;
				}
			TreeReport report;
			const auto placeOf = [&](const void* a_geometry) {
				const auto it = places.find(a_geometry);
				return it == places.end() ? nullptr : &it->second;
			};
			const bool compared = plain.Compare(tree.Last(), placeOf, report);
			Require(!report.Differences(), report.kinds.empty() ? "" : report.kinds.front().name.c_str());
			for (std::uint32_t at = 0; at < tree.Last().entries.Size(); ++at)
				if (const auto& entry = tree.Last().entries[at]; entry.key && entry.Geometry() && tree.Last().InWorld(entry))
					Require(placeOf(entry.key), "a geometry was given no place");
			return compared;
		}
		/** @brief Publishes and takes apart what may go: every message below the floor was delivered. */
		void Step(std::size_t a_most)
		{
			(void)tree.Collect(Floor(), a_most, now++);
			tree.Publish([](Types::Ref&&) {});
			Compare();
			// Ends aren't waited for, so the plain scene may only go as far as the first message still to come.
			plain.Settle(ends.empty() ? Floor() : (std::min)(Floor(), *ends.begin()));
			Compare();
			CheckWhole(*tree.Read());
		}
		void Deliver(std::size_t a_message)
		{
			tree.Apply(sent[a_message]);
			plain.Add(sent[a_message]);
			waiting.erase(sent[a_message].number);
			ends.erase(sent[a_message].number);
		}
		void Finish(Engine& a_engine)
		{
			while (!tree.Collect(~0ull, 3, now)) {}
			tree.Publish([](Types::Ref&&) {});
			Require(Compare(), "the plain scene can't be compared at the end");
			CheckEqual(*tree.Read(), a_engine);
			for (now += Types::kKeptFor; tree.Kept(); ++now)
				(void)tree.Collect(~0ull, 3, now);
			tree.Publish([](Types::Ref&&) {});
			const auto version = tree.Read();
			CheckWhole(*version);
			CheckEqual(*version, a_engine);
			// The tree holds exactly what is in the world.
			std::size_t world = 0;
			for (const auto& object : a_engine.objects)
				world += a_engine.InWorld(*object);
			Require(tree.Size() == world + 1 && !tree.Strangers() && !tree.Ending(), "something stays that left the world");
		}
	};

	/** @brief a_try with every order of the messages the engine sent. */
	template <class Try>
	void ForEachOrder(const Engine& a_engine, const std::string& a_name, Try&& a_try)
	{
		std::vector<std::size_t> order(a_engine.sent.size());
		std::iota(order.begin(), order.end(), std::size_t{ 0 });
		Require(order.size() <= 8, "too many messages for every order");
		do {
			g_case = a_name;
			for (const auto at : order)
				g_case += " " + std::to_string(a_engine.sent[at].number);
			a_try(order);
		} while (std::ranges::next_permutation(order).found);
	}

	void EveryOrder(Engine& a_engine, const std::string& a_name)
	{
		ForEachOrder(a_engine, a_name, [&](const std::vector<std::size_t>& a_order) {
			for (const std::size_t most : { 0, 100 }) {
				Delivery delivery(a_engine);
				for (const auto at : a_order) {
					delivery.Deliver(at);
					delivery.Step(most);
				}
				delivery.Finish(a_engine);
			}
		});
	}

	void ForcedCases()
	{
		using Object = Engine::Object;
		// The edits get the engine, two nodes and a geometry, all of them out of the world.
		const auto forced = [](const std::string& a_name, auto&& a_edits) {
			Engine engine(8);
			a_edits(engine, *engine.objects[2], *engine.objects[4], *engine.objects[1]);
			EveryOrder(engine, a_name);
		};
		forced("a child missing from a capture", [](Engine& engine, Object& node, Object&, Object& child) {
			// Taken out while the subtree was out of the world: the capture that brings it back doesn't name it.
			engine.Attach(node, engine.World());
			engine.Attach(child, node);
			engine.Detach(node);
			node.slots.clear();
			child.parent = nullptr;
			engine.Attach(node, engine.World());
		});
		forced("a capture during a detach", [](Engine& engine, Object& node, Object&, Object& child) {
			// An attach above on another thread finds the child, with a higher number than its Leaving.
			engine.Attach(node, engine.World());
			engine.Attach(child, node);
			engine.Detach(child, [&] { engine.Send(node); });
		});
		forced("attached elsewhere before Left's number", [](Engine& engine, Object& node, Object& other, Object& child) {
			// So Left ends nothing.
			engine.Attach(node, engine.World());
			engine.Attach(other, engine.World());
			engine.Attach(child, node);
			engine.Detach(child, {}, [&] { engine.Attach(child, other); });
		});
		forced("a capture during a detach, and attached elsewhere", [](Engine& engine, Object& node, Object& other, Object& child) {
			engine.Attach(node, engine.World());
			engine.Attach(child, node);
			engine.Detach(child, [&] { engine.Send(node); }, [&] { engine.Attach(other, engine.World()), engine.Attach(child, other); });
		});
		forced("attached under a node that leaves", [](Engine& engine, Object& node, Object&, Object& child) {
			engine.Attach(node, engine.World());
			engine.Detach(node, [&] { engine.Attach(child, node); });
		});
		forced("through a node out of the world", [](Engine& engine, Object& node, Object& away, Object& child) {
			// An old capture still has the child, and nothing reported its way through the other node.
			engine.Attach(node, engine.World());
			engine.Attach(child, node);
			engine.Attach(child, away);
			engine.Detach(child);
		});
		// A listed object keeps its place through a detach and leaves it when unlisted.
		for (const bool unlisted : { false, true })
			forced(unlisted ? "unlisted" : "listed", [&](Engine& engine, Object& node, Object&, Object& child) {
				engine.Attach(node, engine.World());
				engine.Attach(child, node);
				node.listed = true;
				engine.Detach(node);
				if (unlisted)
					engine.List(node, false);
			});
		// The engine closes a list's gaps while another thread attaches above, and then another child comes and one goes.
		forced("gaps closed", [](Engine& engine, Object& node, Object&, Object& first) {
			engine.Attach(node, engine.World());
			for (auto* child : { &first, engine.objects[3].get(), engine.objects[5].get() })
				engine.Attach(*child, node);
			engine.Detach(first);
			engine.Compact(node);
		});
		forced("gaps closed beside a capture, then an attach", [](Engine& engine, Object& node, Object&, Object& first) {
			engine.Attach(first, node);
			engine.Attach(*engine.objects[3], node);
			engine.Attach(node, engine.World());
			engine.Detach(first);
			engine.Compact(node, [&] { engine.Send(node); });
			engine.Attach(*engine.objects[5], node);
		});
		forced("gaps closed, then a detach", [](Engine& engine, Object& node, Object&, Object& first) {
			auto& second = *engine.objects[3];
			engine.Attach(first, node);
			engine.Attach(second, node);
			engine.Attach(node, engine.World());
			engine.Detach(first);
			engine.Compact(node);
			engine.Detach(second);
		});
		// One under the other, and then the other way round.
		Engine engine(5);
		auto &node = *engine.objects[2], &other = *engine.objects[4];
		engine.Attach(node, engine.World());
		engine.Attach(other, node);
		engine.Detach(node);
		engine.Detach(other);
		engine.Attach(other, engine.World());
		engine.Attach(node, other);
		Require(engine.sent.size() == 9, "the messages of two that change places");
		engine.sent.erase(engine.sent.begin());  // so that every order can be tried
		ForEachOrder(engine, "change places", [&](const std::vector<std::size_t>& a_order) {
			Delivery delivery(engine);
			delivery.AddRoot(&engine.World());
			for (const auto at : a_order)
				delivery.Deliver(at);
			delivery.tree.Publish([](Types::Ref&&) {});
			const auto version = delivery.tree.Read();
			CheckWhole(*version);
			Require(version->Find(&node)->parent == version->entries.Find(&other) && version->InWorld(*version->Find(&node)), "two that change places");
		});
	}

	/** @brief Random edits, their messages in random orders and lots, with readers that keep old versions. */
	void RandomRuns()
	{
		for (unsigned seed = 1; seed <= 4000; ++seed) {
			std::mt19937 random(seed);
			Engine engine(4 + static_cast<int>(random() % 12));
			const auto any = [&]() -> Engine::Object& { return *engine.objects[1 + random() % (engine.objects.size() - 1)]; };
			const auto node = [&]() -> Engine::Object& {
				for (;;)
					if (auto& object = *engine.objects[random() % engine.objects.size()]; !object.geometry)
						return object;
			};
			const auto attach = [&](bool a_nested) {
				auto &child = any(), &parent = node();
				// A listed object stays drawn under a parent out of the world. The hooks don't say that, for either index.
				if (Engine::Under(&parent, &child) || (child.listed && !engine.InWorld(parent)))
					return;
				if (random() % 4 == 0)
					child.reference = random() % 3 ? &g_reference[random() % std::size(g_reference)] : nullptr;
				// Another thread's edits fall between its ticket and its capture.
				engine.Attach(child, parent, !a_nested && random() % 4 == 0 ? Engine::Between([&] {
					auto& other = any();
					if (other.parent && !Engine::Under(&child, &other))
						engine.Detach(other);
				}) :
																			  Engine::Between{});
			};
			const auto capture = [&] {
				if (auto& object = node(); engine.InWorld(object))
					engine.Send(object);
			};
			for (unsigned step = 3 + random() % 25; step; --step)
				switch (random() % 9) {
				case 0:
					if (auto& object = any(); object.parent) {
						// Not the same parent again: two edits of one child list don't overlap.
						const auto* const from = object.parent;
						engine.Detach(object, random() % 2 ? Engine::Between(capture) : Engine::Between{}, random() % 2 ? Engine::Between([&] {
							if (auto& parent = node(); &parent != from && !object.parent && !object.listed && !Engine::Under(&parent, &object))
								engine.Attach(object, parent);
						}) :
																														  Engine::Between{});
					}
					break;
				case 1:
					engine.List(any(), random() % 2);
					break;
				case 2:
					capture();
					break;
				case 3:
					engine.Compact(node(), random() % 3 ? Engine::Between{} : Engine::Between(capture));
					break;
				default:
					attach(false);
				}
			for (unsigned shuffle = 0; shuffle < 6; ++shuffle) {
				g_case = "random " + std::to_string(seed) + " order " + std::to_string(shuffle);
				std::vector<std::size_t> order(engine.sent.size());
				std::iota(order.begin(), order.end(), std::size_t{ 0 });
				// The first in number order, the next only locally mixed, the last in any order.
				if (shuffle) {
					const std::size_t reach = shuffle == 5 ? order.size() : 1 + shuffle * 2;
					for (std::size_t n = 0; n + 1 < order.size(); ++n)
						std::swap(order[n], order[n + random() % (std::min)(reach, order.size() - n)]);
				}
				{
					const auto linksOf = [](const Tree::Version& a_version) {
						std::vector<std::pair<const void*, std::uint32_t>> links;
						for (std::uint32_t n = 0; n < a_version.entries.Size(); ++n)
							links.emplace_back(a_version.entries[n].key, a_version.entries[n].parent);
						return links;
					};
					Delivery delivery(engine);
					for (std::size_t at = 0; at < order.size();) {
						const auto held = delivery.tree.Read();
						const auto before = held ? linksOf(*held) : decltype(linksOf(*held)){};
						for (unsigned lot = 1 + random() % 4; lot && at < order.size(); --lot)
							delivery.Deliver(order[at++]);
						delivery.Step(random() % 5);
						if (held) {
							Require(linksOf(*held) == before, "a version changed under its reader");
							CheckWhole(*held);
						}
					}
					delivery.Finish(engine);
				}
				for (const auto& [key, held] : Types::Ref::held)
					Require(!held, "an engine reference is left");
			}
		}
	}

	void ObjectsOfRecords()
	{
		struct Record
		{
			const void *key, *parent, *userData = nullptr;
			std::vector<const void*> children;
			std::uint16_t kind = SceneCapture::kKindNode;
			std::uint8_t gate = 0, formType = 0;
			std::uint32_t formID = 0;
		};
		g_case = "records";
		int key[8];
		std::vector<Record> records;
		const auto at = [&](int a_n) -> const void* { return &key[a_n]; };
		records.push_back({ at(0), nullptr, at(6), { at(1), nullptr, at(2), nullptr } });
		records.push_back({ at(2), at(0), at(7), { nullptr, at(3), at(4) } });
		records.push_back({ at(4), at(2) });
		records.push_back({ at(3), at(2), nullptr, { nullptr } });
		records.push_back({ at(1), at(0), nullptr, { at(5) } });
		records.push_back({ at(5), at(1) });
		records[1].formType = 3, records[1].formID = 77, records[1].gate = 2;
		std::vector<TreeObject> objects;
		Require(TreeObjectsOf(records, { { 1, 4 } }, objects) && objects.size() == 6, "the records are a walk");
		const std::uint32_t parents[] = { 0, 0, 1, 1, 0, 4 }, slots[] = { 0, 2, 2, 1, 0, 0 };
		for (std::size_t n = 0; n < 6; ++n)
			Require(objects[n].key == records[n].key && objects[n].parent == parents[n] && objects[n].slot == slots[n], "a place in the capture");
		Require(objects[0].reference == at(6), "a root's reference");
		Require(objects[1].reference == at(7) && objects[1].formID == 77 && objects[1].formType == 3 && objects[1].gate == 2 && objects[1].cullingMode == 4,
			"what a record says");
		std::swap(records[3], records[5]);
		Require(!TreeObjectsOf(records, {}, objects), "records out of their order");
	}

	/** @brief An older attach under a node the tree has taken apart: its floor has to keep the node. */
	void FloorKeepsEnds()
	{
		Engine engine(4);
		auto &node = *engine.objects[2], &child = *engine.objects[1];
		engine.Attach(node, engine.World());
		engine.Attach(child, node);
		engine.Detach(child);
		// Until the child's attach comes, its end has to be known.
		Delivery delivery(engine);
		g_case = "floor";
		for (const std::size_t at : { 0u, 1u, 3u, 4u }) {
			delivery.Deliver(at);
			delivery.Step(100);
		}
		Require(delivery.tree.Read()->Find(&child), "an end went while an older message was still to come");
		delivery.Deliver(2);
		delivery.Finish(engine);
	}

	/** @brief What left the world answers with its last owner for a time. */
	void LeftStaysKnown()
	{
		g_case = "left";
		Engine engine(7);
		auto &body = *engine.objects[2], &hand = *engine.objects[4], &blade = *engine.objects[1], &other = *engine.objects[6], &loose = *engine.objects[3];
		const Tree::Owner mine{ &g_reference[0] }, its{ &g_reference[1] };
		body.reference = mine.reference;
		other.reference = its.reference;
		Delivery delivery(engine);
		std::size_t sent = 0;
		const auto deliver = [&] {
			for (; sent < engine.sent.size(); ++sent)
				delivery.Deliver(sent);
			delivery.Step(100);
		};
		const auto owner = [&](const Engine::Object& a_object) {
			const auto version = delivery.tree.Read();
			const auto* entry = version->Find(&a_object);
			Require(entry, "an object that somebody may name isn't known");
			return version->OwnerOf(*entry);
		};
		engine.Attach(body, engine.World());
		engine.Attach(other, engine.World());
		engine.Attach(hand, body);
		engine.Attach(blade, hand);
		engine.Attach(loose, engine.World());
		deliver();
		Require(owner(blade) == mine && owner(body) == mine && owner(loose) == Tree::Owner{}, "owners in the world");
		// Another holder may keep the blade alive. The tree doesn't wait for it.
		engine.Detach(hand);
		deliver();
		engine.Detach(body);
		engine.Detach(loose);
		deliver();
		const auto out = [&](const Engine::Object& a_object) {
			const auto version = delivery.tree.Read();
			const auto* entry = version->Find(&a_object);
			return entry && !version->InWorld(*entry);
		};
		// The engine may have freed what a writer's key names and made something else there.
		const auto named = [&](const Engine::Object& a_object) {
			const auto version = delivery.tree.Read();
			std::size_t count = 0;
			const auto visit = [&](const Tree::Entry&) { ++count; };
			version->Answering(&a_object, visit);
			version->KeptUnder(&a_object, visit);
			return count;
		};
		Require(out(blade) && out(hand) && out(body) && out(loose), "an object that left isn't known");
		Require(!named(blade) && !named(loose), "an object that left is still read by its key");
		Require(owner(blade) == mine && owner(hand) == mine && owner(body) == mine && owner(loose) == Tree::Owner{}, "an object that left has another owner than it had");
		Require(!delivery.tree.Read()->MembersOf(mine.reference), "a reference that left still has objects");
		delivery.Step(100);
		Require(!Types::Ref::held[&hand] && !Types::Ref::held[&body] && !Types::Ref::held[&blade] && !Types::Ref::held[&loose], "the tree holds an object that left the world");
		std::size_t holding = 0;
		for (const auto& object : engine.objects)
			holding += Types::Ref::held[&*object] > 0;
		Require(delivery.tree.Held() == holding, "the tree's count of what it holds is off");
		// Back under another owner before its time is over: a new entry.
		const auto kept = delivery.tree.Kept();
		blade.parent = nullptr, hand.slots.clear();
		engine.Attach(blade, other);
		deliver();
		Require(owner(blade) == its && !out(blade) && Types::Ref::held[&blade] == 1, "an object that came back has its old owner");
		Require(delivery.tree.Kept() == kept - 1 && delivery.tree.counts.replaced == 1, "an object that came back revived its kept entry");
		Require(named(blade) == 2, "an object that came back isn't read");
		engine.Detach(blade);
		deliver();
		Require(owner(blade) == its && out(blade), "an object that left again has its old owner");
		delivery.Step(100);
		Require(!Types::Ref::held[&blade], "the tree holds an object that left the world, the second time");
		// Another object at the address before its time is over.
		blade.reference = mine.reference;
		engine.Attach(blade, engine.World());
		deliver();
		Require(owner(blade) == mine && !out(blade) && Types::Ref::held[&blade] == 1, "an address that is used again");
		Require(delivery.tree.counts.replaced == 2, "a new object at a kept address revived the old entry");
		// The lane looks between the detach's two messages.
		engine.Detach(blade, {}, deliver);
		deliver();
		Require(owner(blade) == mine && out(blade), "an object that was taken apart before its detach's second message has no owner");
		for (delivery.now += 2 * Types::kKeptFor; delivery.tree.Kept(); ++delivery.now)
			(void)delivery.tree.Collect(~0ull, 100, delivery.now);
		deliver();
		Require(!delivery.tree.Read()->Find(&hand) && !delivery.tree.Read()->Find(&body) && !delivery.tree.Read()->Find(&loose), "an object that left stays");
		delivery.Finish(engine);
	}

	/** @brief A capture again, under the same parent, in which a plain object has a reference of its own now. */
	void OwnReferenceIsListed()
	{
		g_case = "own reference";
		Tree tree;
		int world, body, hand, blade;
		tree.AddRoot(&world);
		std::uint64_t number = 0;
		const auto attach = [&](const void* a_root, const void* a_parent, const void* a_reference) {
			TreeMessage message;
			message.number = ++number;
			message.root = a_root;
			message.parent = a_parent;
			message.objects.push_back({ .key = a_root, .reference = a_reference, .kind = SceneCapture::kKindNode });
			tree.Apply(message);
			tree.Publish([](Types::Ref&&) {});
		};
		const auto lists = [&](const void* a_key) {
			const auto version = tree.Read();
			bool listed = false;
			if (const auto* row = version->MembersOf(&g_reference[0]))
				for (std::uint32_t n = 0; n < row->count; ++n)
					listed = listed || version->entries[row->members[n]].key == a_key;
			return listed;
		};
		attach(&body, &world, &g_reference[0]);
		attach(&hand, &body, nullptr);
		attach(&blade, &hand, nullptr);
		Require(lists(&body) && !lists(&blade), "a plain object is listed");
		attach(&blade, &hand, &g_reference[1]);
		Require(lists(&blade), "the reference above doesn't list an object that has one of its own now");
		attach(&blade, &hand, nullptr);
		Require(!lists(&blade), "the reference above still lists an object that is plain again");
	}

	/** @brief What a writer's key finds while the capture of its object is on its way. */
	void LinkedIsNotDescribed()
	{
		g_case = "link only";
		Tree tree;
		int world, body, hand;
		tree.AddRoot(&world);
		const auto described = [&](const void* a_key) {
			tree.Publish([](Types::Ref&&) {});
			return tree.Read()->FindDescribed(a_key) != nullptr;
		};
		Require(!described(&body), "an unknown object is described");
		// The hand's capture is numbered first and comes last.
		TreeMessage late{ .number = 2, .root = &hand, .parent = &body };
		late.objects.push_back({ .key = &hand, .kind = SceneCapture::kKindNode | SceneCapture::kKindFadeNode });
		TreeMessage attach{ .number = 1, .root = &body, .parent = &world };
		attach.objects.push_back({ .key = &body, .kind = SceneCapture::kKindNode });
		tree.Apply(attach);
		TreeMessage slots{ .kind = TreeMessage::Kind::Slots, .number = 3, .root = &body, .parent = &body };
		slots.objects.push_back({ .key = &hand, .slot = 1 });
		tree.Apply(slots);
		Require(described(&body) && !described(&hand), "an object that only a link names is described");
		Require(tree.Read()->Find(&hand), "a link names no object");
		tree.Apply(late);
		Require(described(&hand), "a captured object isn't described");
		tree.Apply({ .kind = TreeMessage::Kind::Leaving, .number = 4, .root = &hand });
		for (std::uint64_t now = 0; !tree.Collect(~0ull, 100, now);) {}
		Require(!described(&hand) && tree.Read()->Find(&hand), "an object that is gone is described");
	}

	/** @brief The number that tells the portal judge to judge again. */
	void GatesNumber()
	{
		g_case = "gates";
		Tree tree;
		int world, room, body, part, shelf, book;
		tree.AddRoot(&world);
		std::uint64_t number = 0;
		const auto publish = [&] {
			tree.Publish([](Types::Ref&&) {});
			return tree.Read()->gates;
		};
		const auto attach = [&](const void* a_root, const void* a_parent, std::uint8_t a_gate = 0, std::uint8_t a_mode = 0) {
			TreeMessage message;
			message.number = ++number;
			message.root = a_root;
			message.parent = a_parent;
			message.objects.push_back({ .key = a_root, .gate = a_gate, .cullingMode = a_mode });
			tree.Apply(message);
		};
		attach(&room, &world, 1);
		attach(&shelf, &world);
		auto last = publish();
		const auto changes = [&](bool a_changes, const char* a_what) {
			const auto now = publish();
			Require((now != last) == a_changes, a_what);
			last = now;
		};
		attach(&body, &room);
		changes(true, "an attach under a gate doesn't change the number");
		attach(&part, &body);
		attach(&book, &shelf);
		changes(false, "an attach away from the gates changes the number");
		tree.Apply({ .kind = TreeMessage::Kind::Leaving, .number = ++number, .root = &body });
		changes(true, "a detach under a gate doesn't change the number");
		attach(&room, &world, 1, 2);
		changes(true, "a gate that acts in another way doesn't change the number");
		changes(false, "no edit changes the number");
	}
}

int main()
{
	ObjectsOfRecords();
	ForcedCases();
	FloorKeepsEnds();
	LeftStaysKnown();
	OwnReferenceIsListed();
	LinkedIsNotDescribed();
	GatesNumber();
	RandomRuns();
}
