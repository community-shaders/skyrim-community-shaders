#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DCLF::ScenePublish
{
	/** @brief What a check of the scene tree found: differences by kind, and the first few of each. */
	class TreeReport
	{
	public:
		static constexpr std::size_t kExamples = 5;
		struct Kind
		{
			std::string name;
			std::uint64_t count = 0;
			std::vector<std::string> examples;
		};
		std::vector<Kind> kinds;
		std::uint64_t checked = 0;

		std::uint64_t Differences() const
		{
			std::uint64_t sum = 0;
			for (const auto& kind : kinds)
				sum += kind.count;
			return sum;
		}

		void Add(std::string_view a_kind, const void* a_key, const std::string& a_what = {})
		{
			auto it = std::ranges::find(kinds, a_kind, &Kind::name);
			if (it == kinds.end())
				it = kinds.insert(kinds.end(), Kind{ std::string(a_kind), 0, {} });
			if (++it->count > kExamples)
				return;
			char key[32];
			std::snprintf(key, sizeof(key), "%p", a_key);
			it->examples.push_back(std::string(key) + (a_what.empty() ? "" : " " + a_what));
		}
	};

	/**
	* @brief The scene graph by the simplest rules there are: the messages one after the other in the order of their numbers, each written over what
	* was there. It can't take a message that comes late, so it keeps them until all the older ones have come. SceneTree is checked against it.
	*/
	class PlainScene
	{
	public:
		struct Object
		{
			const void* parent = nullptr;
			std::uint32_t slot = 0;
			std::vector<const void*> children;
			const void* reference = nullptr;
			std::uint16_t kind = 0;
			bool world = false;      // a named root
			bool described = false;  // a capture has named it since it last changed its parent
		};

		void AddRoot(const void* a_key) { settled[a_key].world = true; }
		void Add(const TreeMessage& a_message) { waiting.push_back(a_message); }

		/** @brief Every message numbered below a_floor has been added. */
		void Settle(std::uint64_t a_floor)
		{
			std::ranges::sort(waiting, {}, &TreeMessage::number);
			const auto end = std::ranges::lower_bound(waiting, a_floor, {}, &TreeMessage::number);
			if (end == waiting.begin())
				return;
			for (auto it = waiting.begin(); it != end; ++it)
				Apply(settled, *it);
			waiting.erase(waiting.begin(), end);
			std::erase_if(settled, [](const auto& a_object) { return !a_object.second.world && !a_object.second.parent && a_object.second.children.empty(); });
		}

		/**
		* @brief What was added so far against a_tree, which has the same messages. a_place(geometry) is the SortPlace that its reader holds, or null
		* when it holds none. False, with nothing compared, when the capture is still to come of an object that a list of slots already names.
		*/
		template <class Version, class PlaceOf>
		bool Compare(const Version& a_tree, PlaceOf&& a_place, TreeReport& a_report)
		{
			Objects now = settled;
			std::ranges::sort(waiting, {}, &TreeMessage::number);
			for (const auto& message : waiting)
				Apply(now, message);

			const std::function<bool(const void*)> described = [&](const void* a_key) {
				const auto& object = now.at(a_key);
				return (object.world || object.described) && std::ranges::all_of(object.children, described);
			};
			for (const auto& [key, object] : now)
				if (object.world && !object.parent && !described(key))
					return false;

			ankerl::unordered_dense::map<const void*, std::uint32_t> members;  // by reference
			ankerl::unordered_dense::set<const void*> world;
			const std::function<void(const void*, std::vector<const void*>&)> walk = [&](const void* a_key, std::vector<const void*>& a_owners) {
				const auto& object = now.at(a_key);
				const auto owners = a_owners.size();
				const bool first = object.reference && (!object.parent || now.at(object.parent).reference != object.reference);
				if (object.reference && std::ranges::find(a_owners, object.reference) == a_owners.end())
					a_owners.push_back(object.reference);
				if (!object.world) {
					world.insert(a_key);
					++a_report.checked;
					CompareObject(a_tree, a_key, object, a_report);
					if ((object.kind & SceneCapture::kKindGeometry) || (object.kind & kWatchedKinds) || first)
						for (const void* owner : a_owners)
							++members[owner];
				}
				for (const void* child : object.children)
					walk(child, a_owners);
				a_owners.resize(owners);
			};
			std::vector<const void*> owners;
			for (const auto& [key, object] : now)
				if (object.world && !object.parent)
					walk(key, owners);
			for (std::uint32_t at = 0; at < a_tree.entries.Size(); ++at)
				if (const auto& entry = a_tree.entries[at]; entry.key && !entry.world && !world.contains(entry.key) && a_tree.InWorld(entry))
					a_report.Add("only the tree has it in the world", entry.key);
			for (const auto& [reference, count] : members) {
				const auto* row = a_tree.MembersOf(reference);
				std::uint32_t found = 0;
				for (std::uint32_t n = 0; row && n < row->count; ++n)
					found += world.contains(a_tree.entries[row->members[n]].key);
				if (found != count)
					a_report.Add("a reference's members", reference, std::to_string(found) + " against " + std::to_string(count));
			}
			for (const void* key : world)
				if (now.at(key).kind & kSortKinds)
					CompareOrder(now, key, a_place, a_report);
			for (const void* key : world)
				if (now.at(key).kind & SceneCapture::kKindGeometry)
					CompareNodes(now, key, a_place, a_report);
			return true;
		}

	private:
		using Objects = ankerl::unordered_dense::segmented_map<const void*, Object>;
		Objects settled;
		std::vector<TreeMessage> waiting;

		static void Hang(Objects& a_objects, const void* a_key, const void* a_parent, std::uint32_t a_slot)
		{
			if (const void* old = a_objects[a_key].parent)
				std::erase(a_objects[old].children, a_key);
			a_objects[a_key].described &= a_objects[a_key].parent == a_parent;
			a_objects[a_key].parent = a_parent;
			a_objects[a_key].slot = a_slot;
			if (a_parent)
				a_objects[a_parent].children.push_back(a_key);
		}
		static void Apply(Objects& a_objects, const TreeMessage& a_message)
		{
			switch (a_message.kind) {
			case TreeMessage::Kind::Left:
				if (a_objects[a_message.root].parent == a_message.parent)
					Hang(a_objects, a_message.root, nullptr, 0);
				break;
			case TreeMessage::Kind::Leaving:
				Hang(a_objects, a_message.root, a_message.parent, 0);
				break;
			case TreeMessage::Kind::Slots:
				for (const auto& object : a_message.objects)
					Hang(a_objects, object.key, a_message.root, object.slot);
				break;
			case TreeMessage::Kind::Attached:
				for (const auto& object : a_message.objects) {
					auto& known = a_objects[object.key];
					known.reference = object.reference;
					known.kind = object.kind;
					for (const void* child : std::exchange(known.children, {}))
						a_objects[child].parent = nullptr, a_objects[child].described = false;
				}
				Hang(a_objects, a_message.root, a_message.parent, a_message.slot);
				for (std::size_t n = 1; n < a_message.objects.size(); ++n)
					Hang(a_objects, a_message.objects[n].key, a_message.objects[a_message.objects[n].parent].key, a_message.objects[n].slot);
				for (const auto& object : a_message.objects)
					a_objects[object.key].described = true;
				break;
			}
		}

		template <class Version>
		static void CompareObject(const Version& a_tree, const void* a_key, const Object& a_object, TreeReport& a_report)
		{
			const auto* entry = a_tree.Find(a_key);
			if (!entry || !a_tree.InWorld(*entry)) {
				a_report.Add("not in the tree's world", a_key, entry ? "known" : "unknown");
				return;
			}
			if (entry->parent == kNoEntry || a_tree.entries[entry->parent].key != a_object.parent)
				a_report.Add("another parent", a_key);
			else if (entry->slot != a_object.slot)
				a_report.Add("another slot", a_key, std::to_string(entry->slot) + " against " + std::to_string(a_object.slot));
			if (entry->reference != a_object.reference || entry->kind != a_object.kind)
				a_report.Add("described another way", a_key);
		}

		/** @brief The nodes that a_key's reader says it sorts by are those above it. */
		template <class PlaceOf>
		static void CompareNodes(const Objects& a_objects, const void* a_key, PlaceOf& a_place, TreeReport& a_report)
		{
			const SortPlace* place = a_place(a_key);
			if (!place)
				return;
			const void* ordered = nullptr;
			std::vector<const void*> fades;
			for (const void* at = a_objects.at(a_key).parent; at; at = a_objects.at(at).parent) {
				const auto kind = a_objects.at(at).kind;
				if (!ordered && (kind & SceneCapture::kKindOrdered))
					ordered = at;
				if (kind & SceneCapture::kKindFadeNode)
					fades.push_back(at);
			}
			if (place->ordered != ordered)
				a_report.Add("sorts by another ordered node", a_key);
			if (!std::ranges::equal(fades, place->fadeNodes, {}, {}, [](const auto& a_node) { return a_node.first; }))
				a_report.Add("has other fade nodes above it", a_key);
		}

		/**
		* @brief The readers' ordinals under a_node rise in the order of the slots. A geometry that left leaves a gap. Two children in one slot have
		* no order: one of them is leaving and its message hasn't come.
		*/
		template <class PlaceOf>
		static void CompareOrder(const Objects& a_objects, const void* a_node, PlaceOf& a_place, TreeReport& a_report)
		{
			std::uint32_t last = 0;
			bool any = false, rises = true, order = true;
			const std::function<void(const void*)> walk = [&](const void* a_key) {
				const auto& object = a_objects.at(a_key);
				if (object.kind & SceneCapture::kKindGeometry)
					if (const SortPlace* place = a_place(a_key)) {
						const auto under = [&](std::uint32_t a_index) {
							rises &= !any || a_index > last;
							any = true;
							last = a_index;
						};
						if (a_objects.at(a_node).kind & SceneCapture::kKindOrdered) {
							if (place->ordered == a_node)
								under(place->orderedIndex);
						} else if (const auto fade = std::ranges::find(place->fadeNodes, a_node, [](const auto& a_fade) { return a_fade.first; }); fade != place->fadeNodes.end())
							under(fade->second);
					}
				auto children = object.children;
				std::ranges::sort(children, {}, [&](const void* a_child) { return a_objects.at(a_child).slot; });
				order &= std::ranges::adjacent_find(children, {}, [&](const void* a_child) { return a_objects.at(a_child).slot; }) == children.end();
				for (const void* child : children)
					walk(child);
			};
			walk(a_node);
			if (order && !rises)
				a_report.Add("another order under a node", a_node);
		}
	};
}
