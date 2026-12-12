// The scene index's member set against a plain list: its members, their order, and a backward walk with edits between its steps.

#include "Features/DrawcallLimitFix/Core/Gpu/MemberSet.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using DCLF::ScenePublish::MemberSet;

namespace
{
	void Require(bool a_condition, const char* a_what)
	{
		if (a_condition)
			return;
		std::printf("FAILED: %s\n", a_what);
		std::exit(1);
	}

	const void* Key(std::uintptr_t a_at) { return reinterpret_cast<const void*>(a_at * 16 + 16); }

	/** @brief The rule in its plainest form: a new member at the end, the last one into an erased one's place. */
	struct Model
	{
		std::vector<const void*> members;
		bool insert(const void* a_member)
		{
			if (std::ranges::find(members, a_member) != members.end())
				return false;
			members.push_back(a_member);
			return true;
		}
		bool erase(const void* a_member)
		{
			const auto at = std::ranges::find(members, a_member);
			if (at == members.end())
				return false;
			*at = members.back();
			members.pop_back();
			return true;
		}
	};

	void Same(const MemberSet& a_set, const Model& a_model)
	{
		Require(a_set.size() == a_model.members.size() && a_set.empty() == a_model.members.empty(), "size");
		Require(std::ranges::equal(a_set, a_model.members), "members in order");
		for (std::size_t i = 0; i < a_set.size(); ++i)
			Require(a_set[i] == a_model.members[i], "member by index");
	}

	/** @brief Random edits over a_keys keys: the few keep the set around the size where its form changes, the many grow it. */
	void Edits(std::mt19937& a_random, std::uint32_t a_keys, int a_steps)
	{
		MemberSet set;
		Model model;
		for (int step = 0; step < a_steps; ++step) {
			const void* key = Key(a_random() % a_keys);
			if (a_random() % 5 < 3)
				Require(set.insert(key) == model.insert(key), "insert's answer");
			else
				Require(set.erase(key) == model.erase(key), "erase's answer");
			const void* other = Key(a_random() % a_keys);
			Require(set.contains(other) == (std::ranges::find(model.members, other) != model.members.end()), "contains");
			Same(set, model);
		}
		while (!model.members.empty()) {
			const void* key = model.members[a_random() % model.members.size()];
			Require(set.erase(key) && model.erase(key), "erase to empty");
			Same(set, model);
		}
	}

	/** @brief A leave's walk, from the last member to the first: it takes members out itself, and others come and go between its steps. */
	void Walk(std::mt19937& a_random, std::uint32_t a_first)
	{
		MemberSet set;
		std::vector<const void*> start, gone, seen;
		for (std::uint32_t i = 0; i < a_first; ++i) {
			set.insert(Key(i));
			start.push_back(Key(i));
		}
		std::uintptr_t next = a_first;
		for (std::size_t at = set.size(); at;) {
			const void* member = set[--at];
			seen.push_back(member);
			if (a_random() % 2)
				set.erase(member);
			for (auto edits = a_random() % 4; edits; --edits)
				if (a_random() % 2)
					set.insert(Key(next++));
				else if (!set.empty()) {
					const void* other = set[a_random() % set.size()];
					set.erase(other);
					gone.push_back(other);
				}
			at = (std::min)(at, set.size());
		}
		for (const void* member : start)
			Require(std::ranges::find(seen, member) != seen.end() || std::ranges::find(gone, member) != gone.end(), "the walk missed a member that stayed");
	}
}

int main()
{
	std::mt19937 random{ 1 };
	for (int i = 0; i < 2000; ++i)
		Edits(random, 1 + random() % 10, 60);
	for (int i = 0; i < 20; ++i)
		Edits(random, 400, 2000);
	for (int i = 0; i < 20000; ++i)
		Walk(random, random() % 12);
	for (int i = 0; i < 200; ++i)
		Walk(random, 200);
	std::puts("member set: passed");
	return 0;
}
