// SceneMirror's record maintenance: captures applied newest-wins with later updates replayed over them, detaches, evictions and
// hook updates. Scene lane only.

#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "Utils/Zones.h"

#include <Tracy/Tracy.hpp>
#include <algorithm>
#include <bit>
#include <cassert>
#include <fmt/ranges.h>

#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/MirrorEvents.h"

namespace SceneRenderer
{
	namespace
	{
		using namespace SceneCapture;

	}

	void SceneMirror::Use(const void* a_property, const void* a_layer, const void* a_alpha, int a_delta)
	{
		auto adjust = [this, a_delta](auto& a_map, const void* a_key) {
			if (!a_key)
				return;
			const auto it = a_map.find(a_key);
			if (it == a_map.end())
				return;
			it->second.uses = static_cast<std::uint32_t>(static_cast<int>(it->second.uses) + a_delta);
			if (!it->second.uses) {
				recordsLetGo.push_back(a_key);
				a_map.erase(it);
			}
		};
		for (const void* key : { a_property, a_layer })
			if (const auto it = key ? properties.find(key) : properties.end(); it != properties.end() && static_cast<int>(it->second.uses) + a_delta == 0)
				IndexMaterial(key, it->second.record.material, nullptr);
		adjust(properties, a_property);
		adjust(properties, a_layer);
		adjust(alphas, a_alpha);
	}

	void SceneMirror::Prepare(const Records& a_records, std::uint32_t a_kind, std::uint32_t a_frame, Prepared& a_out)
	{
		auto copy = [&a_records, a_frame](const auto& a_from, auto& a_into) {
			a_into.assign(a_from.begin(), a_from.end());
			for (auto& record : a_into) {
				record.sequence = a_records.sequence;
				if constexpr (requires { record.writer; }) {
					record.writer = 1;
					record.writtenFrame = a_frame;
				}
			}
		};
		switch (a_kind) {
		case 0:
			copy(a_records.nodes, a_out.nodes);
			break;
		case 1:
			copy(a_records.geometries, a_out.geometries);
			break;
		case 2:
			copy(a_records.properties, a_out.properties);
			break;
		default:
			copy(a_records.alphas, a_out.alphas);
			break;
		}
	}

	std::size_t SceneMirror::UnusedRecords() const
	{
		std::size_t unused = 0;
		for (const auto& [key, entry] : properties)
			unused += entry.uses == 0 ? 1 : 0;
		for (const auto& [key, entry] : alphas)
			unused += entry.uses == 0 ? 1 : 0;
		return unused;
	}

	void SceneMirror::Apply(const Records& a_records, Prepared* a_prepared)
	{
		++writes;
		ApplyCapture(a_records, a_prepared);
		if (!a_records.sequence)
			return;
		// Captured after every kept update, so no update is newer than what it read.
		if (a_records.sequence >= recentNewest) {
			++work.replaysSkipped;
			return;
		}
		++work.replaysWalked;
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Replay");
		// Updates numbered after this capture started may be newer than what it read.
		for (const auto& n : a_records.nodes)
			Replay(0, n.key, a_records.sequence);
		// A leaf update's capture, replayed with its geometry, which goes on with the geometry's later updates itself.
		if (!replaying)
			for (const auto& g : a_records.geometries)
				Replay(1, g.key, a_records.sequence);
		for (const auto& p : a_records.properties)
			Replay(2, p.key, a_records.sequence);
		for (const auto& a : a_records.alphas)
			Replay(3, a.key, a_records.sequence);
	}

	void SceneMirror::NoteChange(const void* a_key, std::uint8_t a_type, std::uint32_t a_fields)
	{
		if (a_fields)
			changes[Key(a_key, a_type)] |= a_fields;
	}

	namespace
	{
		struct Selection
		{
			const void* child = nullptr;
			bool current = false;
			bool operator==(const Selection&) const = default;
		};
		Selection SelectionOf(const NodeRecord& a_record) { return { a_record.switchChild, a_record.switchCurrent }; }
	}

	void SceneMirror::ApplyCapture(const Records& a_records, Prepared* a_prepared)
	{
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Capture");
		++applied;
		// A record a newer capture took stays. Two loader threads can capture one shared property and push the older capture last.
		const std::uint64_t sequence = a_records.sequence;
		auto take = [&](auto& a_record, const auto& a_captured, auto* a_ready) {
			using Record = std::decay_t<decltype(a_record)>;
			if (a_record.key && a_record.sequence > sequence) {
				++superseded;
				return;
			}
			if constexpr (!std::is_same_v<Record, NodeRecord>)
				if (a_record.key)
					NoteChange(a_captured.key, std::is_same_v<Record, PropertyRecord> ? 2 : 3, a_record.Differ(a_captured));
			if constexpr (requires { a_record.children; })
				if (a_record.key)
					NoteDropped(a_record, a_captured, sequence);
			if (a_ready) {
				a_record = std::move(*a_ready);
				return;
			}
			a_record = a_captured;
			a_record.sequence = sequence;
			if constexpr (requires { a_record.writer; }) {
				a_record.writer = 1;
				a_record.writtenFrame = SceneRenderer::SceneClock::Step();
			}
		};
		assert(!a_prepared || (a_prepared->nodes.size() == a_records.nodes.size() && a_prepared->geometries.size() == a_records.geometries.size() &&
								  a_prepared->properties.size() == a_records.properties.size() && a_prepared->alphas.size() == a_records.alphas.size()));
		// Properties and alphas first, then the geometries that count their uses.
		for (std::size_t i = 0; i < a_records.properties.size(); ++i) {
			auto& record = properties[a_records.properties[i].key].record;
			const void* before = record.key ? record.material : nullptr;
			take(record, a_records.properties[i], a_prepared ? &a_prepared->properties[i] : nullptr);
			IndexMaterial(a_records.properties[i].key, before, record.material);
		}
		for (std::size_t i = 0; i < a_records.alphas.size(); ++i)
			take(alphas[a_records.alphas[i].key].record, a_records.alphas[i], a_prepared ? &a_prepared->alphas[i] : nullptr);
		for (std::size_t i = 0; i < a_records.geometries.size(); ++i) {
			const auto& g = a_records.geometries[i];
			if (const auto it = geometries.find(g.key); it != geometries.end() && it->second.sequence > sequence) {
				++superseded;
				continue;
			}
			// Count the new record's uses before dropping the old one's, so a property both name keeps its record.
			for (const void* key : { g.property, g.layerProperty })
				if (key)
					++properties[key].uses;
			if (g.alpha)
				++alphas[g.alpha].uses;
			auto [it, inserted] = geometries.try_emplace(g.key);
			if (!inserted) {
				NoteChange(g.key, 1, it->second.Differ(g));
				Use(it->second.property, it->second.layerProperty, it->second.alpha, -1);
				if (it->second.skin && it->second.skin != g.skin)
					UnlinkSkin(it->second.skin, g.key);
			}
			if (a_prepared)
				it->second = std::move(a_prepared->geometries[i]);
			else
				it->second = g;
			it->second.sequence = a_records.sequence;
			if (g.skin) {
				LinkSkin(g.skin, g.key);
				ShareSkinPartition(g.key, sequence);
			}
		}
		// Each property or alpha comes with its geometry, so only this capture's keys can be uncounted. Checking by key avoids walking the maps.
		for (const auto& p : a_records.properties)
			if (const auto it = properties.find(p.key); it != properties.end() && !it->second.uses) {
				IndexMaterial(p.key, it->second.record.material, nullptr);
				recordsLetGo.push_back(p.key);
				properties.erase(it);
			}
		for (const auto& a : a_records.alphas)
			if (const auto it = alphas.find(a.key); it != alphas.end() && !it->second.uses) {
				recordsLetGo.push_back(a.key);
				alphas.erase(it);
			}
		for (std::size_t i = 0; i < a_records.nodes.size(); ++i) {
			const auto& captured = a_records.nodes[i];
			auto& record = nodes[captured.key];
			const void* before = record.key ? record.parent : nullptr;
			const bool known = record.key != nullptr;
			const auto selected = SelectionOf(record);
			take(record, captured, a_prepared ? &a_prepared->nodes[i] : nullptr);
			// Its detach from the old parent may come later, and then keeps this newer record.
			if (before && record.parent != before)
				Unlist(before, captured.key);
			if (known && selected != SelectionOf(record))
				switchesSelected.push_back(captured.key);
		}
		// A detach numbered after this capture was applied first, so the capture put back what had left.
		if (sequence && sequence < leftNewest)
			for (const auto& n : a_records.nodes)
				if (const auto it = left.find(n.key); it != left.end() && it->second > sequence)
					returned.emplace_back(n.key, it->second);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorCaptureApplied{ a_records });
	}

	bool SceneMirror::CapturedAfter(const void* a_key, std::uint64_t a_sequence) const
	{
		if (!a_sequence)
			return false;
		if (const auto it = geometries.find(a_key); it != geometries.end())
			return it->second.sequence > a_sequence;
		const auto it = nodes.find(a_key);
		return it != nodes.end() && it->second.sequence > a_sequence;
	}

	SceneMirror::Subtree SceneMirror::Below(const void* a_root, std::uint64_t a_sequence) const
	{
		Subtree subtree;
		std::vector<const void*> stack{ a_root };
		while (!stack.empty()) {
			const void* key = stack.back();
			stack.pop_back();
			const auto* record = Node(key);
			if (!record)
				continue;
			if (CapturedAfter(key, a_sequence)) {
				++subtree.keptNewer;
				continue;
			}
			if (record->kind & SceneCapture::kKindGeometry)
				subtree.geometries.push_back(static_cast<RE::BSGeometry*>(const_cast<void*>(key)));
			else
				subtree.nodes.push_back(key);
			for (const void* child : record->children)
				if (child && Parent(child) == key)
					stack.push_back(child);
		}
		return subtree;
	}

	void SceneMirror::Unlist(const void* a_parent, const void* a_child)
	{
		const auto parent = nodes.find(a_parent);
		if (parent == nodes.end())
			return;
		auto& children = parent->second.children;
		std::replace(children.begin(), children.end(), a_child, static_cast<const void*>(nullptr));
		while (!children.empty() && !children.back())
			children.pop_back();
	}

	void SceneMirror::EditChild(NodeRecord& a_record, const SceneCapture::Update& a_update)
	{
		// A child that left or moved on after the attach is listed elsewhere or nowhere.
		if (Parent(a_update.child) != a_record.key)
			return;
		auto& children = a_record.children;
		std::replace(children.begin(), children.end(), a_update.child, static_cast<const void*>(nullptr));
		if (a_update.childSlot >= children.size())
			children.resize(a_update.childSlot + 1);
		const void* displaced = std::exchange(children[a_update.childSlot], a_update.child);
		if (displaced)
			dropped.push_back({ displaced, a_record.key, a_update.sequence });
		while (!children.back())
			children.pop_back();
	}

	std::uint64_t SceneMirror::LeftAfter(std::span<const void* const> a_keys, std::uint64_t a_sequence) const
	{
		std::uint64_t newest = 0;
		if (leftNewest > a_sequence)
			for (const void* key : a_keys)
				if (const auto it = left.find(key); it != left.end() && it->second > a_sequence)
					newest = std::max(newest, it->second);
		return newest;
	}

	void SceneMirror::Detach(const void* a_root, const Subtree& a_subtree, std::uint64_t a_sequence)
	{
		++writes;
		++detached;
		if (a_sequence) {
			auto& newest = left[a_root];
			newest = std::max(newest, a_sequence);
			leftNewest = std::max(leftNewest, a_sequence);
		}
		if (a_subtree.geometries.empty() && a_subtree.nodes.empty())
			return;
		if (const auto root = nodes.find(a_root); root != nodes.end())
			Unlist(root->second.parent, a_root);
		for (auto* geometry : a_subtree.geometries) {
			if (const auto it = geometries.find(geometry); it != geometries.end()) {
				Use(it->second.property, it->second.layerProperty, it->second.alpha, -1);
				if (it->second.skin)
					UnlinkSkin(it->second.skin, geometry);
				geometries.erase(it);
			}
			if (nodes.erase(geometry))
				recordsLetGo.push_back(geometry);
		}
		for (const void* node : a_subtree.nodes)
			if (nodes.erase(node))
				recordsLetGo.push_back(node);
		detachedGeometries.insert(detachedGeometries.end(), a_subtree.geometries.begin(), a_subtree.geometries.end());
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorDetached{ a_subtree.geometries, a_subtree.nodes });
	}

	void SceneMirror::NoteDropped(const NodeRecord& a_before, const NodeRecord& a_after, std::uint64_t a_sequence)
	{
		// A cell's category nodes hold thousands of children. The engine's lists keep a child's slot, so few slots differ.
		const auto& after = a_after.children;
		std::vector<const void*> moved;
		for (std::size_t i = 0; i < a_before.children.size(); ++i)
			if (const void* child = a_before.children[i]; child && (i >= after.size() || after[i] != child))
				moved.push_back(child);
		KeySet now;
		if (moved.size() > 8)
			now.insert(after.begin(), after.end());
		for (const void* child : moved)
			if (now.empty() ? std::ranges::find(after, child) == after.end() : !now.contains(child))
				dropped.push_back({ child, a_before.key, a_sequence });
	}

	std::vector<std::pair<const void*, std::uint64_t>> SceneMirror::TakeOrphans(std::uint64_t a_round)
	{
		auto orphans = std::exchange(returned, {});
		std::erase_if(dropped, [&](Dropped& a_dropped) {
			const auto* child = Node(a_dropped.child);
			const auto* parent = Node(a_dropped.parent);
			// Gone by its own detach, captured again or moved, or its parent lists it again.
			if (!child || child->parent != a_dropped.parent || CapturedAfter(a_dropped.child, a_dropped.sequence) ||
				(parent && std::ranges::find(parent->children, a_dropped.child) != parent->children.end()))
				return true;
			if (!a_dropped.round)
				a_dropped.round = a_round;
			// The push in progress at the capture may have missed a detach. The one after it has every older detach.
			if (a_round < a_dropped.round + 2)
				return false;
			orphans.emplace_back(a_dropped.child, a_dropped.sequence);
			return true;
		});
		return orphans;
	}

	void SceneMirror::Evict(const void* a_key, std::string_view a_what)
	{
		++writes;
		const auto* root = Node(a_key);
		if (!root)
			return;
		const Subtree subtree = Below(a_key, 0);
		const std::size_t records = subtree.geometries.size() + subtree.nodes.size();
		// The RTTI is static data so its name is safe to read. The record's own name may not be.
		const auto* rtti = static_cast<const RE::NiRTTI*>(root->rtti);
		// Lights leave by ShadowSceneNode's queued removal and cameras likewise, through no hooked function. DCLF draws neither.
		if (rtti && rtti->name && std::string_view(rtti->name).starts_with("Ni") &&
			(std::string_view(rtti->name).ends_with("Light") || std::string_view(rtti->name) == "NiCamera")) {
			++lightEvictions;
			Detach(a_key, subtree, 0);
			--detached;
			return;
		}
		++evictions;
		evictedRecords += records;
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorEvicted{ a_key, rtti ? rtti->name : nullptr, records, a_what });
		if (firstEviction.empty()) {
			std::size_t depth = 0;
			for (const void* at = root->parent; at && depth < 64; at = Node(at) ? Node(at)->parent : nullptr)
				++depth;
			firstEviction = fmt::format("{} held as a {} {} deep (captured frame {}, {} records under it), now {}", a_key, rtti && rtti->name ? rtti->name : "?", depth,
				root->capturedFrame, records, a_what);
		}
		Detach(a_key, subtree, 0);
		--detached;
	}

	std::pair<std::uint8_t, const void*> SceneMirror::TypeOf(const SceneCapture::Update& a_update)
	{
		return std::visit(
			[&](const auto& a_record) -> std::pair<std::uint8_t, const void*> {
				using T = std::decay_t<decltype(a_record)>;
				return { static_cast<std::uint8_t>(std::is_same_v<T, NodeRecord> ? 0 : std::is_same_v<T, GeometryRecord> ? 1 : std::is_same_v<T, PropertyRecord> ? 2 : 3),
					a_record.key };
			},
			a_update.record);
	}

	void SceneMirror::BeginBatch(std::uint64_t a_floor)
	{
		++batch;
		// The floor of the batch before, all of which has been applied.
		const std::uint64_t settled = std::exchange(floor, a_floor);
		std::erase_if(left, [settled](const auto& a_left) { return a_left.second < settled; });
		if (left.empty())
			leftNewest = 0;
		while (!recent.empty() && recent.front().batch + 2 < batch && recent.front().update.sequence < settled) {
			if (const auto it = recentLast.find(recent.front().key); it != recentLast.end() && it->second == recentBase)
				recentLast.erase(it);
			recent.pop_front();
			++recentBase;
			++work.forgotten;
		}
		if (recent.empty())
			recentNewest = 0;
	}

	void SceneMirror::Remember(std::uintptr_t a_key, SceneCapture::Update&& a_update)
	{
		const std::uint64_t index = recentBase + recent.size();
		const auto [it, inserted] = recentLast.try_emplace(a_key, index);
		const std::uint64_t previous = inserted ? ~0ull : std::exchange(it->second, index);
		recentNewest = std::max(recentNewest, a_update.sequence);
		++work.remembered;
		recent.push_back(Recent{ batch, a_key, previous, std::move(a_update) });
	}

	std::pair<std::uint8_t, const void*> SceneMirror::Update(const SceneCapture::Update& a_update)
	{
		SceneCapture::Update copy = a_update;
		return UpdateTaking(copy);
	}

	std::pair<std::uint8_t, const void*> SceneMirror::UpdateTaking(SceneCapture::Update& a_update)
	{
		++writes;
		++updates;
		const auto [type, key] = TypeOf(a_update);
		const auto* named = std::get_if<GeometryRecord>(&a_update.record);
		const void* skin = named && !key ? named->skin : nullptr;
		std::pair<std::uint8_t, const void*> result{ type, nullptr };
		std::vector<const void*> sharers;
		if (skin) {
			sharers = GeometriesOfSkin(skin);
			for (const void* sharer : sharers)
				UpdateSharer(a_update, sharer);
			if (sharers.empty())
				++updatesUnheld;
		} else {
			result = UpdateRecord(a_update);
		}
		// The record is moved and the rest copied, since the caller's event still reads them.
		if (const void* object = skin ? skin : key) {
			SceneCapture::Update kept;
			kept.fields = a_update.fields;
			kept.record = std::move(a_update.record);
			kept.leaf = a_update.leaf;
			kept.sequence = a_update.sequence;
			kept.hiddenSite = a_update.hiddenSite;
			kept.child = a_update.child;
			kept.childSlot = a_update.childSlot;
			const std::uint64_t sequence = kept.sequence;
			Remember(Key(object, type), std::move(kept));
			// Two threads can push their writes of one object in the other order. The newer value stays.
			if (sequence && sequence < recentNewest) {
				if (!skin)
					Replay(type, object, sequence);
				for (const void* sharer : sharers)
					Replay(1, sharer, sequence);
			}
		}
		return result;
	}

	void SceneMirror::Later(std::uintptr_t a_key, std::uint64_t a_after, std::vector<const SceneCapture::Update*>& a_out) const
	{
		const auto it = recentLast.find(a_key);
		if (it == recentLast.end())
			return;
		for (std::uint64_t at = it->second; at != ~0ull && at >= recentBase;) {
			const auto& r = recent[static_cast<std::size_t>(at - recentBase)];
			if (r.update.sequence > a_after)
				a_out.push_back(&r.update);
			at = r.previous;
		}
	}

	void SceneMirror::UpdateSharer(const SceneCapture::Update& a_update, const void* a_geometry)
	{
		// A record with buffers of its own is drawn whole, whatever the skin shows.
		const auto* record = Geometry(a_geometry);
		if (!record || record->ownBuffers || record->skin != std::get<GeometryRecord>(a_update.record).skin)
			return;
		SceneCapture::Update update = a_update;
		std::get<GeometryRecord>(update.record).key = a_geometry;
		UpdateRecord(update);
	}

	void SceneMirror::Replay(std::uint8_t a_type, const void* a_key, std::uint64_t a_after)
	{
		std::vector<const SceneCapture::Update*> later;
		Later(Key(a_key, a_type), a_after, later);
		// Updates of a skin at an address a geometry had before, and the other way round, are not this object's.
		std::erase_if(later, [&](const auto* a_update) { return TypeOf(*a_update).second != a_key; });
		if (a_type == 1) {
			// Its skin's updates too: of the one it has, and of each one a later update gives it.
			std::vector<const void*> skins;
			auto add = [&](const void* a_skin) {
				if (a_skin && std::ranges::find(skins, a_skin) == skins.end())
					skins.push_back(a_skin);
			};
			if (const auto* record = Geometry(a_key))
				add(record->skin);
			for (const auto* update : later) {
				if (update->fields & GeometryRecord::kSkin)
					add(std::get<GeometryRecord>(update->record).skin);
				if (update->leaf)
					for (const auto& geometry : update->leaf->geometries)
						if (geometry.key == a_key)
							add(geometry.skin);
			}
			const std::size_t own = later.size();
			for (const void* skin : skins)
				Later(Key(skin, 1), a_after, later);
			later.erase(std::remove_if(later.begin() + static_cast<std::ptrdiff_t>(own), later.end(), [](const auto* a_update) { return TypeOf(*a_update).second != nullptr; }),
				later.end());
		}
		if (later.empty())
			return;
		// A later update may have been pushed first, so apply them in sequence order.
		std::ranges::reverse(later);
		std::ranges::stable_sort(later, {}, [](const auto* a_update) { return a_update->sequence; });
		const bool outer = std::exchange(replaying, true);
		for (const auto* update : later) {
			++replayed;
			if (TypeOf(*update).second)
				UpdateRecord(*update);
			else
				UpdateSharer(*update, a_key);
		}
		replaying = outer;
	}

	std::pair<std::uint8_t, const void*> SceneMirror::UpdateRecord(const SceneCapture::Update& a_update)
	{
		auto [type, key] = TypeOf(a_update);
		bool held = false;
		std::visit(
			[&](const auto& a_record) {
				using T = std::decay_t<decltype(a_record)>;
				auto assign = [&](auto& a_map, auto a_get) {
					if (const auto it = a_map.find(key); it != a_map.end()) {
						auto& record = a_get(it->second);
						held = true;
						// Written before the record's capture started, so the capture already has it and may hold newer values.
						if (a_update.sequence && a_update.sequence < record.sequence) {
							++stale;
							return;
						}
						if constexpr (!std::is_same_v<T, NodeRecord>)
							if (!a_update.leaf) {
								std::uint32_t written = a_update.fields;
								if constexpr (std::is_same_v<T, GeometryRecord>)
									written |= (written & GeometryRecord::kSkin) ? GeometryRecord::kDismember : 0u;  // the skin's flags come with it
								NoteChange(key, type, record.Differ(a_record) & written);
							}
						if (!a_update.leaf)
							record.Assign(a_record, a_update.child ? a_update.fields & ~NodeRecord::kChildren : a_update.fields);
						if constexpr (std::is_same_v<T, NodeRecord>)
							if (a_update.child)
								EditChild(record, a_update);
					}
				};
				if constexpr (std::is_same_v<T, NodeRecord>) {
					const auto it = a_update.fields & NodeRecord::kSwitch ? nodes.find(key) : nodes.end();
					const auto selected = it != nodes.end() ? SelectionOf(it->second) : Selection{};
					assign(nodes, [](auto& a_value) -> NodeRecord& { return a_value; });
					if (it != nodes.end() && selected != SelectionOf(it->second))
						switchesSelected.push_back(key);
				} else if constexpr (std::is_same_v<T, GeometryRecord>) {
					// RaceMenu stores a cloned skin instance straight into an overlay, so a skin update moves the lookup.
					const auto before = geometries.find(key);
					const void* skinBefore = before != geometries.end() ? before->second.skin : nullptr;
					assign(geometries, [](auto& a_value) -> GeometryRecord& { return a_value; });
					if (const auto after = geometries.find(key); after != geometries.end() && !a_update.leaf && after->second.skin != skinBefore) {
						if (skinBefore)
							UnlinkSkin(skinBefore, key);
						if (after->second.skin)
							LinkSkin(after->second.skin, key);
					}
					if (held && !a_update.leaf && (a_update.fields & GeometryRecord::kSkin))
						ShareSkinPartition(key, a_update.sequence);
				} else if constexpr (std::is_same_v<T, PropertyRecord>) {
					const auto before = properties.find(key);
					const void* materialBefore = before != properties.end() ? before->second.record.material : nullptr;
					assign(properties, [](auto& a_value) -> PropertyRecord& { return a_value.record; });
					if (const auto after = properties.find(key); after != properties.end())
						IndexMaterial(key, materialBefore, after->second.record.material);
				} else {
					assign(alphas, [](auto& a_value) -> AlphaRecord& { return a_value.record; });
				}
			},
			a_update.record);
		if (!held) {
			++updatesUnheld;
			return { type, nullptr };
		}
		if (a_update.leaf && !(a_update.sequence && type == 1 && geometries.contains(key) && a_update.sequence < geometries.find(key)->second.sequence)) {
			Apply(*a_update.leaf);
			--applied;
		}
		for (std::uint32_t bits = a_update.fields; bits; bits &= bits - 1)
			++updated[type][std::countr_zero(bits)];
		return { type, key };
	}

	void SceneMirror::LinkSkin(const void* a_skin, const void* a_key)
	{
		auto& keys = geometriesBySkin[a_skin].geometries;
		if (std::ranges::find(keys, a_key) == keys.end())
			keys.push_back(a_key);
	}

	void SceneMirror::UnlinkSkin(const void* a_skin, const void* a_key)
	{
		const auto it = geometriesBySkin.find(a_skin);
		if (it == geometriesBySkin.end())
			return;
		std::erase(it->second.geometries, a_key);
		if (it->second.geometries.empty())
			geometriesBySkin.erase(it);
	}

	void SceneMirror::ShareSkinPartition(const void* a_key, std::uint64_t a_sequence)
	{
		const auto taken = geometries.find(a_key);
		if (taken == geometries.end() || !taken->second.skinPartition || taken->second.ownBuffers)
			return;
		const auto it = geometriesBySkin.find(taken->second.skin);
		if (it == geometriesBySkin.end())
			return;
		auto& sharers = it->second;
		if (taken->second.skinPartition == sharers.partition) {
			sharers.sequence = std::max(sharers.sequence, a_sequence);
			return;
		}
		auto give = [this](const GeometryRecord& a_from, GeometryRecord& a_to) {
			a_to.skinPartition = a_from.skinPartition;
			a_to.skinData = a_from.skinData;
			a_to.boneCount = a_from.boneCount;
			a_to.partitions = a_from.partitions;
			NoteChange(a_to.key, 1, GeometryRecord::kSkin);
		};
		if (a_sequence < sharers.sequence) {
			for (const void* key : sharers.geometries)
				if (const auto from = geometries.find(key); from != geometries.end() && from->second.skinPartition == sharers.partition && !from->second.ownBuffers) {
					give(from->second, taken->second);
					break;
				}
			return;
		}
		sharers.partition = taken->second.skinPartition;
		sharers.sequence = a_sequence;
		for (const void* key : sharers.geometries)
			if (const auto to = geometries.find(key); to != geometries.end() && to->second.skinPartition != sharers.partition && !to->second.ownBuffers)
				give(taken->second, to->second);
	}

	std::vector<const void*> SceneMirror::GeometriesOfSkin(const void* a_skin) const
	{
		const auto it = geometriesBySkin.find(a_skin);
		return it != geometriesBySkin.end() ? it->second.geometries : std::vector<const void*>{};
	}

	const NodeRecord* SceneMirror::Node(const void* a_key) const
	{
		const auto it = nodes.find(a_key);
		return it != nodes.end() ? &it->second : nullptr;
	}

	const GeometryRecord* SceneMirror::Geometry(const void* a_key) const
	{
		const auto it = geometries.find(a_key);
		return it != geometries.end() ? &it->second : nullptr;
	}

	const PropertyRecord* SceneMirror::Property(const void* a_key) const
	{
		const auto it = properties.find(a_key);
		return it != properties.end() ? &it->second.record : nullptr;
	}

	std::vector<const void*> SceneMirror::PropertiesOfMaterial(const void* a_material) const
	{
		const auto it = propertiesByMaterial.find(a_material);
		return it != propertiesByMaterial.end() ? it->second : std::vector<const void*>{};
	}

	void SceneMirror::IndexMaterial(const void* a_property, const void* a_before, const void* a_after)
	{
		if (a_before == a_after)
			return;
		if (a_before)
			if (const auto it = propertiesByMaterial.find(a_before); it != propertiesByMaterial.end()) {
				std::erase(it->second, a_property);
				if (it->second.empty()) {
					propertiesByMaterial.erase(it);
					materialsLetGo.push_back(a_before);
				}
			}
		if (a_after) {
			auto& keys = propertiesByMaterial[a_after];
			if (std::ranges::find(keys, a_property) == keys.end())
				keys.push_back(a_property);
		}
	}

	const AlphaRecord* SceneMirror::Alpha(const void* a_key) const
	{
		const auto it = alphas.find(a_key);
		return it != alphas.end() ? &it->second.record : nullptr;
	}

	SceneCapture::LeafView SceneMirror::Leaf(const void* a_key) const
	{
		SceneCapture::LeafView view;
		view.node = Node(a_key);
		view.geometry = Geometry(a_key);
		if (!view.node || !view.geometry)
			return view;
		view.parent = view.node->parent ? Node(view.node->parent) : nullptr;
		view.property = view.geometry->property ? Property(view.geometry->property) : nullptr;
		view.layer = view.geometry->Layer() ? Property(view.geometry->Layer()) : nullptr;
		view.alpha = view.geometry->alpha ? Alpha(view.geometry->alpha) : nullptr;
		view.fadeNode = view.property && view.property->fadeNode ? Node(view.property->fadeNode) : nullptr;
		view.layerFadeNode = view.layer && view.layer->fadeNode ? Node(view.layer->fadeNode) : nullptr;
		return view;
	}
}
