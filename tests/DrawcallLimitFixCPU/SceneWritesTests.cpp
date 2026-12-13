// The write hooks' values (SceneWrites.h) against a small engine: whatever one thread does between two steps of another, the lane ends with what
// the engine holds.

#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneWrites.h"

#include <ORGModuleServices/Async/ThreadLogs.h>

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace DCLF;
	using namespace DCLF::ScenePublish;

	std::string g_case;

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "SceneWritesTests: %s (%s)\n", a_what, g_case.c_str());
		std::fflush(stderr);
		std::abort();
	}

	struct TreeTypes
	{
		using Ref = const void*;
		static constexpr std::size_t kObjectBuckets = 4, kReferenceBuckets = 2;
		static constexpr std::uint64_t kKeptFor = 5, kRound = 1;
		static Ref Hold(const void* a_key) { return a_key; }
		static bool OnlyHolder(const Ref&) { return true; }
	};
	using Tree = SceneTree<TreeTypes>;

	// What the hooks log. A property has two parts, whose writers report one each.
	struct NodeWrite
	{
		int bound = 0;
	};
	struct PlaceWrite
	{
		int place = 0;
		bool updated = false;
	};
	struct PointersWrite
	{
		const void* property = nullptr;
	};
	struct FlagsWrite
	{
		int flags = 0;
	};
	struct AlphaWrite
	{
		int alpha = 0;
	};

	struct Types
	{
		enum Kind : std::size_t
		{
			kNode,
			kPlace,
			kPointers,
			kProperty
		};
		struct Place
		{
			int place = 0;
			bool updated = false;
			std::vector<std::byte> bytes;
		};
		struct Pointers
		{
			const void* property = nullptr;
			template <class Visit>
			void Shared(Visit&& a_visit) const
			{
				if (property)
					a_visit(std::integral_constant<std::size_t, kProperty>{}, property);
			}
		};
		struct Property
		{
			int flags = 0, alpha = 0;
		};
		using Values = std::tuple<int, Place, Pointers, Property>;
		using Writes = std::tuple<NodeWrite, PlaceWrite, PointersWrite, FlagsWrite, AlphaWrite>;
		template <class W>
		static constexpr std::size_t kSlotKind = []<std::size_t... At>(std::index_sequence<At...>) {
			return ((std::is_same_v<W, std::tuple_element_t<At, Writes>> ? At : 0) + ...);
		}(std::make_index_sequence<std::tuple_size_v<Writes>>{});
		static std::uint64_t Hash(const NodeWrite& a_write) { return static_cast<std::uint64_t>(a_write.bound); }
		static std::uint64_t Hash(const PlaceWrite& a_write) { return static_cast<std::uint64_t>(a_write.place) * 2 + a_write.updated; }
		static std::uint64_t Hash(const PointersWrite& a_write) { return reinterpret_cast<std::uintptr_t>(a_write.property); }
		static std::uint64_t Hash(const FlagsWrite& a_write) { return static_cast<std::uint64_t>(a_write.flags); }
		static std::uint64_t Hash(const AlphaWrite& a_write) { return static_cast<std::uint64_t>(a_write.alpha); }
		static constexpr ValueTarget Of(std::type_identity<NodeWrite>) { return { kNode }; }
		static constexpr ValueTarget Of(std::type_identity<PlaceWrite>) { return { kPlace }; }
		static constexpr ValueTarget Of(std::type_identity<PointersWrite>) { return { kPointers }; }
		static constexpr ValueTarget Of(std::type_identity<FlagsWrite>) { return { kProperty, 0 }; }
		static constexpr ValueTarget Of(std::type_identity<AlphaWrite>) { return { kProperty, 1 }; }
		using Bytes = std::span<const std::byte>;
		static bool Same(int a_value, const NodeWrite& a_write, Bytes) { return a_value == a_write.bound; }
		static bool Same(const Place& a_value, const PlaceWrite& a_write, Bytes a_bytes)
		{
			return a_value.place == a_write.place && a_value.updated == a_write.updated && std::ranges::equal(a_value.bytes, a_bytes);
		}
		static bool Same(const Pointers& a_value, const PointersWrite& a_write, Bytes) { return a_value.property == a_write.property; }
		static bool Same(const Property& a_value, const FlagsWrite& a_write, Bytes) { return a_value.flags == a_write.flags; }
		static bool Same(const Property& a_value, const AlphaWrite& a_write, Bytes) { return a_value.alpha == a_write.alpha; }
		static void Put(int& a_value, const NodeWrite& a_write, Bytes) { a_value = a_write.bound; }
		static void Put(Place& a_value, const PlaceWrite& a_write, Bytes a_bytes) { a_value = { a_write.place, a_write.updated, { a_bytes.begin(), a_bytes.end() } }; }
		static void Put(Pointers& a_value, const PointersWrite& a_write, Bytes) { a_value.property = a_write.property; }
		static void Put(Property& a_value, const FlagsWrite& a_write, Bytes) { a_value.flags = a_write.flags; }
		static void Put(Property& a_value, const AlphaWrite& a_write, Bytes) { a_value.alpha = a_write.alpha; }
	};

	/** @brief What a reader of the values has: it must never miss a change. */
	struct Out
	{
		std::map<const void*, int> nodes;
		std::map<const void*, Types::Place> places;
		std::map<const void*, Types::Pointers> pointers;
		std::map<const void*, Types::Property> properties;
		template <std::size_t Kind>
		auto& Of()
		{
			if constexpr (Kind == Types::kNode)
				return nodes;
			else if constexpr (Kind == Types::kPlace)
				return places;
			else if constexpr (Kind == Types::kPointers)
				return pointers;
			else
				return properties;
		}
		template <std::size_t Kind, class V>
		void Write(const void* a_key, const V& a_value, const auto&, std::span<const std::byte>)
		{
			Of<Kind>().insert_or_assign(a_key, a_value);
		}
		template <std::size_t Kind>
		void Remove(const void* a_key)
		{
			Of<Kind>().erase(a_key);
		}
	};

	// The mutations that the tests have to notice.
	enum class Wrong
	{
		None,
		NumberFirst,    // a hook takes its number before the engine's write
		NoKeys,         // a hook doesn't log its key
		NothingWaits,   // the lane lets go of what it has no object for
		FloorLater,     // the floor is read after the logs were taken
		WriteFirst,     // an attach reads its values before its number
		ReadFirst,      // a read takes its order after it read
		RepeatsSeed,    // an attach leaves out what the last read found
		BeginLater,     // an attach says that it is under way after it read its values
		AppliedLater,   // a hook reads how far the tree is after the version
		NotItsOwn,      // a hook's thread attached something that the hook doesn't know
		OneNumber,      // a hook's values have no number of their own
		JudgesFirst,    // an attach asks whether a place is the world update's before its read has an order
		RemembersNo,    // an attach remembers that an object wasn't placed yet
		NoEnds          // the lane takes whatever has a value as in the world
	};
	Wrong g_wrong = Wrong::None;

	int g_references[4];

	struct Record
	{
		const void* key = nullptr;
		const void* parent = nullptr;
		const void* userData = nullptr;
		std::uint32_t kind = 0;
	};

	struct World
	{
		struct Property
		{
			int flags = 1, alpha = 1;
		};
		struct Object
		{
			Object* parent = nullptr;
			std::vector<Object*> children;
			const void* own = nullptr;  // its reference, for what is below it as well
			std::uint32_t kind = 0;
			int place = 1, bound = 1;
			bool updated = false;
			Property* property = nullptr;
			const void* Reference() const
			{
				for (const auto* at = this; at; at = at->parent)
					if (at->own)
						return at->own;
				return nullptr;
			}
			bool Geometry() const { return (kind & SceneCapture::kKindGeometry) != 0; }
			bool Watched() const
			{
				const void* const reference = Reference();
				return (!Geometry() && (kind & kWatchedKinds)) || (reference && (!parent || parent->Reference() != reference));
			}
		};

		// The values an attach sends with its message.
		struct Seeds
		{
			std::vector<ObjectWrite<NodeWrite>> nodes;
			std::vector<ObjectWrite<PlaceWrite>> places;
			std::vector<ObjectWrite<PointersWrite>> pointers;
			std::vector<ObjectWrite<FlagsWrite>> flags;
			std::vector<ObjectWrite<AlphaWrite>> alphas;
		};
		struct Sent
		{
			TreeMessage message;
			Seeds seeds;
		};
		struct Tag;
		using Logs = org::async::ThreadLogs<Tag, KeyWrite, ObjectWrite<NodeWrite>, ObjectWrite<PlaceWrite>, ObjectWrite<PointersWrite>, ObjectWrite<FlagsWrite>, ObjectWrite<AlphaWrite>>;

		std::mt19937 random;
		std::vector<std::unique_ptr<Object>> objects;
		std::vector<std::unique_ptr<Property>> properties;
		std::uint64_t number = 0;
		ReadOrders<8> orders;
		std::multiset<std::uint64_t> holds;
		std::vector<Sent> inbox;
		AttachesUnderWay attaching;
		std::uint64_t applied = 0;
		std::uint32_t threads = 0;
		std::uint64_t whole = 0;
		Tree tree;
		LatestValues<Types> values;
		Out out;
		std::vector<LatestValues<Types>::OwedRead> owed;
		int next = 2;             // the next value written
		bool editing = false;     // a thread edits the graph
		int walks = 0;            // threads that update a subtree: the engine doesn't take one apart meanwhile
		bool cutting = false;     // the main thread is at its cut
		std::uint64_t time = 0;

		const bool narrow;  // all that happens, happens to two objects, so that many threads meet at one value

		World(unsigned a_seed, bool a_narrow) :
			random(a_seed), narrow(a_narrow)
		{
			for (int n = 0; n < 4; ++n)
				properties.push_back(std::make_unique<Property>());
			for (int n = 0; n < 14; ++n) {
				auto& object = *objects.emplace_back(std::make_unique<Object>());
				if (n % 2)
					object.kind = SceneCapture::kKindGeometry, object.property = properties[Pick(4)].get();
				else
					object.kind = SceneCapture::kKindNode | (n % 6 == 2 ? SceneCapture::kKindFadeNode : n % 6 == 4 ? SceneCapture::kKindOrdered : 0u);
				if (n && Pick(3) == 0)
					object.own = &g_references[Pick(4)];
			}
			tree.AddRoot(&g_references);  // where the world hangs
			const auto hold = Hold();
			Send(*objects[0], ++number, ++threads, nullptr);
			LetGo(hold);
			Pass();
		}
		~World()
		{
			(void)Logs::TakeAll([](const auto&, auto) {});
		}
		int Any() { return narrow ? 1 + Pick(2) : 1 + Pick(13); }
		int Pick(int a_count) { return static_cast<int>(random() % static_cast<unsigned>(a_count)); }
		bool InWorld(const Object& a_object)
		{
			const Object* top = &a_object;
			while (top->parent)
				top = top->parent;
			return top == objects[0].get();
		}
		template <class Visit>
		static void Under(Object& a_object, Visit&& a_visit)
		{
			a_visit(a_object);
			for (auto* child : std::vector(a_object.children))
				Under(*child, a_visit);
		}

		// ---- The engine's threads: fibers, each of which may stop at any Step while others go on ----

		struct Thread
		{
			World* world = nullptr;
			void* fiber = nullptr;
			std::function<void()> runs;
			bool done = false;
		};
		std::vector<std::unique_ptr<Thread>> running;
		Thread* current = nullptr;  // null: the test itself, or nothing runs beside it
		void* scheduler = nullptr;
		bool forced = false;  // the test says who goes on: every Step stops

		static void __stdcall Run(void* a_thread)
		{
			auto& thread = *static_cast<Thread*>(a_thread);
			thread.runs();
			thread.done = true;
			thread.world->Stop();
		}
		void Stop() { SwitchToFiber(scheduler); }
		/** @brief Between two steps of a thread: others may go on meanwhile. */
		void Step()
		{
			if (current && (forced || Pick(3) == 0))
				Stop();
		}
		Thread& Start(std::function<void()> a_runs)
		{
			scheduler = GetCurrentFiber();
			auto& thread = *running.emplace_back(std::make_unique<Thread>());
			thread.world = this;
			thread.runs = std::move(a_runs);
			thread.fiber = CreateFiber(64 * 1024, &Run, &thread);
			Require(thread.fiber, "no fiber");
			return thread;
		}
		/** @brief a_thread goes on to its next stop. */
		void Resume(Thread& a_thread)
		{
			current = &a_thread;
			SwitchToFiber(a_thread.fiber);
			current = nullptr;
			if (!a_thread.done)
				return;
			DeleteFiber(a_thread.fiber);
			std::erase_if(running, [&](const auto& a_one) { return a_one.get() == &a_thread; });
		}
		/** @brief a_thread goes on until a_holds, or to its end without one. */
		void Until(Thread& a_thread, const std::function<bool()>& a_holds)
		{
			while (!a_holds()) {
				Require(std::ranges::any_of(running, [&](const auto& a_one) { return a_one.get() == &a_thread; }), "a thread ended before its stop");
				Resume(a_thread);
			}
		}
		void Finish(Thread& a_thread)
		{
			while (std::ranges::any_of(running, [&](const auto& a_one) { return a_one.get() == &a_thread; }))
				Resume(a_thread);
		}
		/** @brief a_count threads, a few at a time, in any order of their steps. */
		void Threads(int a_count)
		{
			while (a_count || !running.empty()) {
				if (a_count && (running.empty() || (running.size() < 5 && Pick(4) == 0))) {
					(void)Start([this] { One(); });
					--a_count;
				}
				Resume(*running[static_cast<std::size_t>(Pick(static_cast<int>(running.size())))]);
			}
		}
		void One()
		{
			switch (Pick(editing || walks ? 7 : 10)) {
			case 0:
			case 1:
				if (!passing)
					Pass();
				break;
			case 2:
				if (!std::exchange(cutting, true)) {
					Cut();
					cutting = false;
				}
				break;
			case 3:
			case 4:
				Update(*objects[Any()], ++threads, nullptr);
				break;
			case 5:
				WriteProperty(*properties[Pick(4)]);
				break;
			case 6:
				Move(*objects[Any()]);
				break;
			case 7:
				Swap(*objects[narrow ? 1 : 1 + 2 * Pick(6)]);
				break;
			default:
				Edit();
				break;
			}
		}
		std::uint64_t Number()
		{
			Step();
			const auto taken = ++number;
			Step();
			return taken;
		}

		// ---- The hooks ----

		/** @brief a_read() as a_key's next read: its write, and whether it repeats the one before it. */
		template <class ReadValue>
		auto Ordered(const void* a_key, std::uint64_t a_number, bool& a_repeats, ReadValue&& a_read)
		{
			using W = decltype(a_read());
			constexpr auto kind = Types::kSlotKind<W>;
			ObjectWrite<W> write{ a_key, a_number };
			if (g_wrong != Wrong::ReadFirst)
				write.order = orders.Next(a_key, kind);
			Step();
			write.value = a_read();
			Step();
			if (g_wrong == Wrong::ReadFirst)
				write.order = orders.Next(a_key, kind);
			a_repeats = orders.Repeats(a_key, kind, write.order, Types::Hash(write.value));
			return write;
		}
		template <class ReadValue>
		void Log(const void* a_key, std::uint64_t a_number, bool a_always, ReadValue&& a_read)
		{
			bool repeats = false;
			auto write = Ordered(a_key, a_number, repeats, a_read);
			if (repeats && !a_always) {
				++leftOut;
				return;
			}
			write.after = g_wrong == Wrong::OneNumber ? a_number : ++number;
			Step();
			std::vector<std::byte> bytes;
			if constexpr (requires { write.value.place; })
				bytes = BytesOf(write.value.place);
			(void)Logs::Append(write, bytes);
		}
		static std::vector<std::byte> BytesOf(int a_place)
		{
			std::vector<std::byte> bytes{ std::byte(a_place), std::byte(a_place >> 8), std::byte(7) };
			bytes.resize(static_cast<std::size_t>(a_place % 4));
			return bytes;
		}
		std::uint64_t leftOut = 0, seeds = 0, judged = 0;
		void Read(const void* a_key, bool a_geometry, bool a_watched, std::uint64_t a_number, bool a_always = false)
		{
			Step();
			const auto& object = *static_cast<const Object*>(a_key);
			if (a_geometry)
				Log(a_key, a_number, a_always, [&] { return PlaceWrite{ object.place, object.updated }; });
			if (a_watched)
				Log(a_key, a_number, a_always, [&] { return NodeWrite{ object.bound }; });
		}
		struct OwnAttach
		{
			std::uint64_t number;
			AttachedObjects objects;
		};
		void Publish(const void* a_key, bool a_under, std::uint32_t a_thread, const OwnAttach* a_own)
		{
			const auto taken = Number();
			auto none = attaching.None(applied);
			Step();
			const auto version = tree.Read();
			Step();
			if (g_wrong == Wrong::AppliedLater)
				none = attaching.None(applied);
			whole += none;
			const auto write = PublishKey(
				a_key, a_under, taken, a_thread, version ? &*version : nullptr,
				[&](auto&& a_visit) {
					if (a_own)
						a_visit(a_own->objects);
				},
				[&](const void* a_read, bool a_geometry, bool a_watched) { Read(a_read, a_geometry, a_watched, taken); });
			Step();
			if (g_wrong != Wrong::NoKeys && !none)
				(void)Logs::Append(write);
		}
		/** @brief The engine places a_object and what is below it, and the hooks after it. */
		void Update(Object& a_object, std::uint32_t a_thread, const OwnAttach* a_own)
		{
			std::uint64_t early = 0;
			if (g_wrong == Wrong::NumberFirst)
				early = ++number;
			const void* const reference = a_object.Reference();
			const int value = ++next;
			++walks;
			Under(a_object, [&](Object& a_at) {
				a_at.place = a_at.bound = value;
				a_at.updated = true;
				Step();
			});
			--walks;
			if (early) {
				const auto version = tree.Read();
				(void)Logs::Append(PublishKey(
					reference ? reference : &a_object, false, early, a_thread, version ? &*version : nullptr, [](auto&&) {}, [&](const void* a_read, bool a_geometry, bool a_watched) { Read(a_read, a_geometry, a_watched, early); }));
				return;
			}
			if (!forced && Pick(2))
				Publish(reference ? reference : &a_object, false, a_thread, a_own);
			Publish(&a_object, true, a_thread, a_own);
		}
		/** @brief One object's bound, by a hook that names it. */
		void Move(Object& a_object)
		{
			a_object.bound = ++next;
			const auto taken = Number();
			const auto& object = a_object;
			Log(&object, taken, false, [&] { return NodeWrite{ object.bound }; });
		}
		void WriteProperty(Property& a_property)
		{
			const bool flags = Pick(2);
			(flags ? a_property.flags : a_property.alpha) = ++next;
			const auto taken = Number();
			flags ? Log(&a_property, taken, false, [&] { return FlagsWrite{ a_property.flags }; }) : Log(&a_property, taken, false, [&] { return AlphaWrite{ a_property.alpha }; });
		}
		void LogProperty(const Property* a_property, std::uint64_t a_number)
		{
			if (!a_property)
				return;
			Log(a_property, a_number, true, [&] { return FlagsWrite{ a_property->flags }; });
			Step();
			Log(a_property, a_number, true, [&] { return AlphaWrite{ a_property->alpha }; });
		}
		void Swap(Object& a_geometry)
		{
			a_geometry.property = Pick(5) ? properties[Pick(4)].get() : nullptr;
			const auto hold = Hold();
			const auto taken = Number();
			LogProperty(a_geometry.property, taken);
			Step();
			// Another swap may have come since: that one logs its property.
			Log(&a_geometry, taken, false, [&] { return PointersWrite{ a_geometry.property }; });
			LetGo(hold);
		}

		void LetGo(std::uint64_t a_hold) { holds.erase(holds.find(a_hold)); }
		std::uint64_t Hold()
		{
			return *holds.insert(number + 1);
		}

		void Send(Object& a_root, std::uint64_t a_number, std::uint32_t a_thread, OwnAttach* a_own)
		{
			Sent sent;
			auto& message = sent.message;
			message.number = a_number;
			message.thread = a_thread;
			message.root = &a_root;
			message.parent = a_root.parent ? static_cast<const void*>(a_root.parent) : &g_references;
			std::vector<Record> records;
			const std::function<void(Object&, std::uint32_t)> capture = [&](Object& a_object, std::uint32_t a_parent) {
				const auto at = static_cast<std::uint32_t>(message.objects.size());
				TreeObject object;
				object.key = &a_object;
				object.parent = a_parent;
				object.reference = a_object.Reference();
				object.kind = static_cast<std::uint16_t>(a_object.kind);
				message.objects.push_back(object);
				records.push_back({ &a_object, a_object.parent, a_object.Reference(), a_object.kind });
				for (auto* child : a_object.children)
					capture(*child, at);
			};
			capture(a_root, 0);
			Step();
			if (g_wrong != Wrong::BeginLater)
				attaching.Begin(a_number);
			AttachedObjects attached(records);
			for (const auto* at = a_root.parent; at; at = at->parent) {
				attached.AddAbove(at);
				if (at->own)
					attached.AddAbove(at->own);
			}
			ankerl::unordered_dense::set<const Object*> placed, no;
			for (const auto& [key, end, geometry, watched] : attached.objects) {
				Step();
				const auto& object = *static_cast<const Object*>(key);
				Require(watched || !object.Watched(), "an attach doesn't know a watched object");
				const auto seed = [&](auto& a_out, const void* a_of, auto&& a_read) {
					bool repeats = false;
					const auto write = Ordered(a_of, a_number, repeats, a_read);
					if (!repeats || g_wrong != Wrong::RepeatsSeed)
						a_out.push_back(write);
					++seeds;
					return write.value;
				};
				if (watched)
					seed(sent.seeds.nodes, key, [&] { return NodeWrite{ object.bound }; });
				Step();
				if (!geometry)
					continue;
				const auto updated = [&] {
					const bool yes = Placed<Object>(object, a_root, placed, [&](const Object& a_at) {
						const bool composed = !no.contains(&a_at) && a_at.updated;
						if (!composed && g_wrong == Wrong::RemembersNo)
							no.insert(&a_at);
						Step();
						return composed;
					});
					++judged;
					Step();
					return yes;
				};
				const bool early = g_wrong == Wrong::JudgesFirst && updated();
				seed(sent.seeds.places, key, [&] {
					const bool yes = g_wrong == Wrong::JudgesFirst ? early : updated();
					return PlaceWrite{ object.place, yes };
				});
				const auto* property = static_cast<const Property*>(seed(sent.seeds.pointers, key, [&] { return PointersWrite{ object.property }; }).property);
				if (property) {
					seed(sent.seeds.flags, property, [&] { return FlagsWrite{ property->flags }; });
					seed(sent.seeds.alphas, property, [&] { return AlphaWrite{ property->alpha }; });
				}
			}
			Step();
			if (g_wrong == Wrong::BeginLater)
				attaching.Begin(a_number);
			if (g_wrong == Wrong::WriteFirst) {
				message.number = a_number = ++number;
				const auto renumber = [&](auto&... a_writes) { (std::ranges::for_each(a_writes, [&](auto& a_write) { a_write.number = a_number; }), ...); };
				renumber(sent.seeds.nodes, sent.seeds.places, sent.seeds.pointers, sent.seeds.flags, sent.seeds.alphas);
			}
			inbox.push_back(std::move(sent));
			if (a_own)
				*a_own = { a_number, std::move(attached) };
		}
		/** @brief The engine hangs a_object under a_above, and the hook after it. Whether that brought it into the world. */
		bool Attach(Object& a_object, Object& a_above, std::uint32_t a_thread, OwnAttach& a_own)
		{
			a_above.children.push_back(&a_object);
			a_object.parent = &a_above;
			Step();
			const auto hold = Hold();
			const auto taken = Number();
			const bool sends = InWorld(a_object);
			if (sends)
				Send(a_object, taken, a_thread, &a_own);
			LetGo(hold);
			return sends;
		}
		template <class Change>
		void Detach(Object& a_object, Change&& a_change)
		{
			Object& parent = *a_object.parent;
			inbox.push_back({ { TreeMessage::Kind::Leaving, ++number, &a_object }, {} });
			Step();
			a_change();
			std::erase(parent.children, &a_object);
			a_object.parent = nullptr;
			Under(a_object, [](Object& a_at) { a_at.updated = false; });
			Step();
			inbox.push_back({ { TreeMessage::Kind::Left, ++number, &a_object, &parent }, {} });
			Step();
		}
		/** @brief An attach, a detach or a move, with its hooks. */
		void Edit()
		{
			editing = true;
			const auto change = [&] {
				while (walks)
					Stop();
			};
			auto& object = *objects[Any()];
			if (object.parent)
				Detach(object, change);
			auto& above = *objects[2 * Pick(7)];
			bool cycle = false;
			for (const Object* at = &above; at; at = at->parent)
				cycle |= at == &object;
			if (!cycle && Pick(3)) {
				change();
				const auto thread = ++threads;
				OwnAttach own{ 0, AttachedObjects(std::vector<Record>{}) };
				const bool sends = Attach(object, above, thread, own);
				editing = false;
				Step();
				if (Pick(3)) {
					const bool itself = sends && Pick(2);
					Update(object, itself || g_wrong == Wrong::NotItsOwn ? thread : ++threads, itself ? &own : nullptr);
				}
			} else
				editing = false;
		}

		// ---- The lane and the main thread ----

		bool passing = false;
		std::uint64_t Floor() const { return holds.empty() ? number + 1 : (std::min)(*holds.begin(), number + 1); }
		void Pass()
		{
			passing = true;
			auto floor = Floor();
			Step();
			const bool tidy = Pick(2);
			if (g_wrong != Wrong::FloorLater)
				Logs::Mark();
			Step();
			const auto messages = std::exchange(inbox, {});
			Step();
			const auto seed = [&](const auto& a_writes) {
				for (const auto& write : a_writes)
					values.Seed(write, {}, out);
			};
			for (const auto& [message, seeds] : messages) {
				tree.Apply(message);
				for (const auto& write : seeds.places) {
					values.Seed(write, BytesOf(write.value.place), out);
				}
				seed(seeds.nodes), seed(seeds.pointers), seed(seeds.flags), seed(seeds.alphas);
			}
			if (tidy)
				(void)tree.Collect(floor, 1000, ++time);
			tree.Publish([](const void*) {});
			Step();
			applied = floor;
			for (const void* key : tree.TakeApart())
				values.Gone(key, out);
			Step();
			if (g_wrong == Wrong::FloorLater)
				Logs::Mark();
			(void)Logs::TakeMarked([&]<class W>(const W& a_write, std::span<const std::byte> a_bytes) {
				if constexpr (std::is_same_v<W, KeyWrite>)
					values.Log(a_write);
				else {
					const auto* entry = tree.Last().Find(a_write.key);
					const auto* held = values.Find<Types::kPlace>(a_write.key);
					const auto before = held ? held->place : 0;
					values.Log(a_write, a_bytes, tree.Last(), !tree.Ending() || g_wrong == Wrong::NoEnds, out);
					Require(!held || !entry || tree.Last().InWorld(*entry) || before == values.Find<Types::kPlace>(a_write.key)->place, "an object that left moves");
				}
			});
			if (g_wrong == Wrong::FloorLater)
				Step(), floor = Floor();
			if (g_wrong == Wrong::NothingWaits)
				floor = ~std::uint64_t{ 0 };
			values.Settle(tree.Last(), floor, tree.LastEntered(), [&](const void* a_key) { return tree.EnteredWith(a_key); }, out);
			const auto fresh = values.TakeOwed();
			owed.insert(owed.end(), fresh.begin(), fresh.end());
			passing = false;
		}
		/** @brief The main thread's cut: what is owed is read. */
		void Cut()
		{
			const auto keys = std::exchange(owed, {});
			if (keys.empty())
				return;
			const auto taken = Number();
			const auto version = tree.Read();
			for (const auto& [key, place] : keys)
				if (version->Find(key))
					Read(key, place, !place, taken, true);
		}

		void Check()
		{
			Require(running.empty() && holds.empty() && !editing && !walks, "the test is over early");
			Pass();
			Cut();
			Pass();
			Pass();
			(void)tree.Collect(Floor(), 1000, ++time);
			tree.Publish([](const void*) {});
			for (const void* key : tree.TakeApart())
				values.Gone(key, out);
			Pass();
			Require(!values.Owed() && !values.Waits(), "something is still owed or waits");
			std::set<const void*> used;
			for (const auto& object : objects) {
				const bool inWorld = InWorld(*object);
				const auto* node = values.Find<Types::kNode>(object.get());
				const auto* place = values.Find<Types::kPlace>(object.get());
				const auto* pointers = values.Find<Types::kPointers>(object.get());
				if (!inWorld) {
					Require(!node && !place && !pointers, "an object that left has values");
					continue;
				}
				if (object->Watched())
					Require(node && *node == object->bound, "a bound is old");
				if (!object->Geometry())
					continue;
				Require(place && place->place == object->place, "a place is old");
				bool updated = true;
				for (const auto* at = object.get(); at != objects[0].get(); at = at->parent)
					updated &= at->updated;
				Require(place->updated || !updated, "a place that the world update made is taken for an older one");
				Require(object->updated || !place->updated, "a place from before the world update is taken for its own");
				Require(place->bytes.size() == static_cast<std::size_t>(object->place % 4), "a place's bytes are another's");
				Require(pointers && pointers->property == object->property, "a property isn't the geometry's");
				if (!object->property)
					continue;
				used.insert(object->property);
				const auto* property = values.Find<Types::kProperty>(object->property);
				Require(property && property->flags == object->property->flags && property->alpha == object->property->alpha, "a property's values are old");
			}
			Require(values.Size<Types::kProperty>() == used.size() && out.properties.size() == used.size(), "a property that nothing uses has values");
			for (const auto& [key, value] : out.nodes)
				Require(values.Find<Types::kNode>(key) && *values.Find<Types::kNode>(key) == value, "a reader missed a bound");
			for (const auto& [key, value] : out.places)
				Require(values.Find<Types::kPlace>(key) && values.Find<Types::kPlace>(key)->place == value.place, "a reader missed a place");
			for (const auto& [key, value] : out.properties)
				Require(values.Find<Types::kProperty>(key)->alpha == value.alpha && values.Find<Types::kProperty>(key)->flags == value.flags, "a reader missed a property");
			Require(out.places.size() == values.Size<Types::kPlace>() && out.pointers.size() == values.Size<Types::kPointers>(), "a reader has more or less");
		}
	};

	/**
	* @brief A hook takes its number and stops. An attach with a later number reads the old value. Another write comes, and the first hook reads and
	* logs it. The lane has no object for it yet. The second hook finds what the first one did and logs nothing.
	*/
	void LateRead()
	{
		g_case = "a late read";
		World world(1, false);
		auto& node = *world.objects[2];  // a fade node
		node.bound = 10;
		world.forced = true;
		auto& first = world.Start([&] { world.Move(node); });
		const auto before = world.number;
		world.Until(first, [&] { return world.number > before; });
		World::OwnAttach own{ 0, AttachedObjects(std::vector<Record>{}) };
		auto& attach = world.Start([&] { (void)world.Attach(node, *world.objects[0], ++world.threads, own); });
		world.Until(attach, [&, read = world.seeds] { return world.seeds > read; });
		auto& second = world.Start([&] { world.Move(node); });
		const auto taken = world.number;
		world.Until(second, [&] { return world.number > taken; });
		world.Finish(first);
		world.Pass();
		world.Finish(second);
		world.Finish(attach);
		world.Check();
	}

	/**
	* @brief A node with two geometries moves to another parent. Its attach finds that the first one isn't placed yet, and then the engine's world
	* update places both. The lane still has them from before, so the update's hook reads them, before the attach reads the second one.
	*/
	void PlacedMeanwhile()
	{
		g_case = "placed during the attach";
		World world(1, false);
		auto& node = *world.objects[2];
		for (int n : { 1, 3 }) {
			node.children.push_back(world.objects[n].get());
			world.objects[n]->parent = &node;
		}
		node.own = nullptr;
		const auto attach = [&] {
			World::OwnAttach own{ 0, AttachedObjects(std::vector<Record>{}) };
			(void)world.Attach(node, *world.objects[0], ++world.threads, own);
		};
		attach();
		world.Pass();
		for (int after = 1; after <= 2; ++after) {
			world.forced = true;
			auto& moves = world.Start([&] {
				world.Detach(node, [] {});
				// They lie at the node's origin, so their places agree with the node's old one.
				for (auto* child : node.children)
					child->updated = true;
				attach();
			});
			world.Until(moves, [&, before = world.judged] { return world.judged == before + after; });
			auto& places = world.Start([&] { world.Update(node, ++world.threads, nullptr); });
			world.Finish(places);
			world.Finish(moves);
			world.forced = false;
			world.Check();
		}
	}

	/** @brief A thread whose number an ended one had would pass for the one that sent that one's attach (Wrong::NotItsOwn). */
	void ThreadNumbers()
	{
		g_case = "thread numbers";
		std::set<std::uint32_t> numbers{ ThreadNumber() };
		// Enough that the system gives ids again.
		for (int n = 0; n < 4000; ++n)
			std::thread([&] {
				const auto number = ThreadNumber();
				Require(number == ThreadNumber() && numbers.insert(number).second, "two threads have one number");
			}).join();
	}

	/** @brief Each key of an attach finds its objects, one that isn't its own finds none. */
	void AttachNames()
	{
		g_case = "attach names";
		std::array<std::uint64_t, 256> memory{};
		const auto key = [&](std::size_t a_at) { return static_cast<const void*>(&memory[2 * a_at]); };
		AttachedObjects attached;
		for (std::size_t count : { 9, 1, 5, 80, 9 }) {
			// A chain: the third object has a reference, so the ones below it have too.
			std::vector<Record> records;
			for (std::size_t n = 0; n < count; ++n)
				records.push_back({ key(n), key(n ? n - 1 : 100), n == 2 ? key(101) : nullptr, SceneCapture::kKindGeometry });
			attached.Assign(records);
			attached.AddAbove(key(100));
			attached.AddAbove(key(102));
			const auto found = [&](const void* a_key) {
				std::size_t objects = 0;
				attached.Answering(a_key, [&](const auto&) { ++objects; });
				return objects;
			};
			for (std::size_t n = 0; n < count; ++n)
				Require(found(key(n)) == count - n, "an object's key doesn't find what is below it");
			Require(found(key(101)) == (count > 2 ? count : 0), "a reference doesn't find its objects");
			Require(found(key(100)) == count && found(key(102)) == count, "what is above doesn't find the objects");
			Require(!found(key(103)) && !found(nullptr), "a key that isn't there finds objects");
		}
	}

	void EveryOrder(unsigned a_from, unsigned a_to, bool a_narrow)
	{
		LatestValues<Types>::Counts all;
		std::uint64_t leftOut = 0, whole = 0;
		for (auto seed = a_from; seed < a_to; ++seed) {
			g_case = (a_narrow ? "narrow seed " : "seed ") + std::to_string(seed);
			World world(seed, a_narrow);
			for (int round = 0; round < 4; ++round) {
				world.Threads(24);
				world.Check();
			}
			all.owed += world.values.counts.owed;
			all.waited += world.values.counts.waited;
			all.refused += world.values.counts.refused;
			all.older += world.values.counts.older;
			all.same += world.values.counts.same;
			leftOut += world.leftOut;
			whole += world.whole;
		}
		if (g_wrong == Wrong::None) {
			std::printf("owed %llu, waited %llu, refused %llu, older %llu, same %llu, left out %llu, no attach under way %llu\n", static_cast<unsigned long long>(all.owed), static_cast<unsigned long long>(all.waited),
				static_cast<unsigned long long>(all.refused), static_cast<unsigned long long>(all.older), static_cast<unsigned long long>(all.same), static_cast<unsigned long long>(leftOut), static_cast<unsigned long long>(whole));
			Require(a_narrow || (all.owed && all.waited && all.refused && all.older && all.same && leftOut && whole), "the orders don't reach every case");
		}
	}
}

int main(int a_count, char** a_arguments)
{
	if (a_count > 1)
		g_wrong = static_cast<Wrong>(std::atoi(a_arguments[1]));
	(void)ConvertThreadToFiber(nullptr);
	const unsigned from = a_count > 2 ? std::atoi(a_arguments[2]) : 0, to = a_count > 3 ? std::atoi(a_arguments[3]) : 4000;
	ThreadNumbers();
	AttachNames();
	LateRead();
	PlacedMeanwhile();
	EveryOrder(from, to, true);
	EveryOrder(from, to, false);
	std::puts("SceneWritesTests: passed");
	return 0;
}
