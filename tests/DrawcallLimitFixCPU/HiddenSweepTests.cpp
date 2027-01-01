// The hidden sweep's walk: every object is read once a round, in steps of any size, and whatever changes in the tree between two steps the walk
// follows only what is in the tree now. The order of its reads against the scene mirror's writes is in SceneMirrorTests.
#include "Check.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweepRules.h"

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <vector>

namespace
{
	struct Object
	{
		std::vector<Object*> children;
		bool node = true;
	};

	/** @brief The objects in the graph. Any access to another one is a stale address followed. */
	std::set<const Object*> g_alive;

	struct Tree
	{
		using Object = ::Object;
		static std::uint32_t Slots(Object& a_object)
		{
			Require(g_alive.contains(&a_object), "an object that left was read");
			return a_object.node ? static_cast<std::uint32_t>(a_object.children.size()) : 0u;
		}
		static Object* Child(Object& a_object, std::uint32_t a_slot)
		{
			Require(a_slot < Slots(a_object), "a slot past the end was read");
			return a_object.children[a_slot];
		}
	};
	using Cursor = SceneRenderer::HiddenSweep::TreeCursor<Tree, 8>;

	struct Graph
	{
		std::vector<std::unique_ptr<Object>> objects;

		~Graph() { g_alive.clear(); }
		Object* Make(bool a_node = true)
		{
			objects.push_back(std::make_unique<Object>());
			objects.back()->node = a_node;
			g_alive.insert(objects.back().get());
			return objects.back().get();
		}
		/** @brief The memory stays, so that a test sees a read of it. */
		void Free(Object* a_object)
		{
			g_alive.erase(a_object);
			for (auto* child : a_object->children)
				if (child)
					Free(child);
		}
	};

	/** @brief root: a(a1, -, a2(a3)), -, b, c(c1) */
	struct Small : Graph
	{
		Object *root = Make(), *a = Make(), *a1 = Make(false), *a2 = Make(), *a3 = Make(false), *b = Make(false), *c = Make(), *c1 = Make(false);
		Small()
		{
			root->children = { a, nullptr, b, c };
			a->children = { a1, nullptr, a2 };
			a2->children = { a3 };
			c->children = { c1 };
		}
		std::vector<Object*> Order() const { return { root, a, a1, a2, a3, b, c, c1 }; }
	};

	void ARoundReadsEachOnce()
	{
		for (std::uint32_t step = 1; step <= 12; ++step) {
			Small graph;
			Cursor cursor;
			for (int round = 0; round < 3; ++round) {
				std::vector<Object*> read;
				std::uint32_t slots = 0;
				for (bool ended = false; !ended;) {
					const auto out = cursor.Walk(graph.root, step, [&](Object& a_object) { read.push_back(&a_object); });
					Require(out.slots <= step, "more slots than asked for");
					slots += out.slots;
					ended = out.ended;
				}
				Require(read == graph.Order(), "a round reads each object once, in order");
				Require(slots == 10, "an empty slot counts as one");
			}
		}
	}

	void NothingToRead()
	{
		Graph graph;
		Cursor cursor;
		const auto none = [](Object&) { Require(false, "nothing is there to read"); };
		Require(cursor.Walk(nullptr, 5, none).ended, "no root ends at once");
		auto* leaf = graph.Make(false);
		Require(!cursor.Walk(leaf, 0, none).ended, "no slots, no step");
		int read = 0;
		const auto out = cursor.Walk(leaf, 5, [&](Object&) { ++read; });
		Require(out.ended && out.slots == 1 && read == 1, "a root without children");
	}

	void WhatLeavesIsNotFollowed()
	{
		// Stopped inside a2, which then goes with what is above it.
		Small graph;
		Cursor cursor;
		std::vector<Object*> read;
		const auto visit = [&](Object& a_object) { read.push_back(&a_object); };
		Require(!cursor.Walk(graph.root, 5, visit).ended && read.back() == graph.a2, "the first step ends at a2");
		graph.root->children[0] = nullptr;
		graph.Free(graph.a);
		read.clear();
		Require(cursor.Walk(graph.root, 100, visit).ended, "the rest is read");
		Require(read == std::vector{ graph.b, graph.c, graph.c1 }, "the walk goes on behind what left");
	}

	void AnotherInItsPlace()
	{
		Small graph;
		Cursor cursor;
		std::vector<Object*> read;
		const auto visit = [&](Object& a_object) { read.push_back(&a_object); };
		cursor.Walk(graph.root, 5, visit);
		auto* other = graph.Make();
		auto* under = graph.Make(false);
		other->children = { under };
		graph.a->children[2] = other;
		graph.Free(graph.a2);
		read.clear();
		cursor.Walk(graph.root, 100, visit);
		Require(read == std::vector{ other, under, graph.b, graph.c, graph.c1 }, "what took the place is read too");
	}

	void AnotherRoot()
	{
		Small first, second;
		Cursor cursor;
		std::vector<Object*> read;
		const auto visit = [&](Object& a_object) { read.push_back(&a_object); };
		cursor.Walk(first.root, 5, visit);
		first.Free(first.root);
		read.clear();
		Require(cursor.Walk(second.root, 100, visit).ended && read == second.Order(), "another root is read from its start");
	}

	void DeeperThanTheCursor()
	{
		Graph graph;
		auto* root = graph.Make();
		auto* at = root;
		for (int i = 0; i < 20; ++i) {
			auto* child = graph.Make();
			at->children = { child };
			at = child;
		}
		Cursor cursor;
		int read = 0;
		Require(cursor.Walk(root, 100, [&](Object&) { ++read; }).ended && read == 10, "the walk stops at its depth and ends");
	}

	/** @brief Random edits between random steps: a round always ends, and one without edits reads the whole tree. */
	void RandomEdits()
	{
		std::mt19937 random(7);
		const auto below = [&](std::size_t a_end) { return static_cast<std::size_t>(random() % a_end); };
		for (int run = 0; run < 200; ++run) {
			Graph graph;
			auto* root = graph.Make();
			const auto live = [&] {
				std::vector<std::pair<Object*, int>> out{ { root, 0 } };
				for (std::size_t i = 0; i < out.size(); ++i)
					for (auto* child : out[i].first->children)
						if (child)
							out.push_back({ child, out[i].second + 1 });
				return out;
			};
			const auto edit = [&] {
				const auto all = live();
				const auto [parent, depth] = all[below(all.size())];
				if (depth > 6 || (parent->children.size() < 5 && below(3))) {
					if (depth <= 6)
						parent->children.push_back(below(5) ? graph.Make() : nullptr);
				} else if (!parent->children.empty()) {
					auto& child = parent->children[below(parent->children.size())];
					if (child)
						graph.Free(child);
					child = nullptr;
				}
			};
			for (int i = 0; i < 60; ++i)
				edit();
			Cursor cursor;
			for (int i = 0; i < 200; ++i) {
				cursor.Walk(root, 1 + static_cast<std::uint32_t>(below(9)), [](Object& a_object) { Require(g_alive.contains(&a_object), "an object that left was given out"); });
				edit();
			}
			for (int i = 0; !cursor.Walk(root, 7, [](Object&) {}).ended; ++i)
				Require(i < 10000, "a round ends");
			std::map<Object*, int> read;
			while (!cursor.Walk(root, 7, [&](Object& a_object) { ++read[&a_object]; }).ended) {}
			const auto all = live();
			Require(read.size() == all.size() && std::ranges::all_of(all, [&](const auto& a_entry) { return read[a_entry.first] == 1; }), "a quiet round reads the tree");
		}
	}

	/** @brief The limit follows what the reads find: a world shown at once is followed fast, a few objects that flicker cost nothing. */
	void TheLimitFollowsTheShare()
	{
		using namespace SceneRenderer::HiddenSweep;
		Require(ManyDiffer(200, 256) && ManyDiffer(32, 256) && ManyDiffer(512, 4096), "a part of the world");
		Require(!ManyDiffer(31, 256) && !ManyDiffer(511, 4096), "a few in many");
		Require(!ManyDiffer(4, 5) && !ManyDiffer(0, 0), "a few in a small batch");
	}
}

int main()
{
	TheLimitFollowsTheShare();
	ARoundReadsEachOnce();
	NothingToRead();
	WhatLeavesIsNotFollowed();
	AnotherInItsPlace();
	AnotherRoot();
	DeeperThanTheCursor();
	RandomEdits();
}
