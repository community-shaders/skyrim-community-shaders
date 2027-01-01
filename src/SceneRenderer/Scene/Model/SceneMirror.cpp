#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "Utils/Zones.h"

#include <Tracy/Tracy.hpp>
#include <algorithm>
#include <bit>
#include <cassert>
#include <fmt/ranges.h>
#include <utility>

#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/MirrorEvents.h"

namespace SceneRenderer
{
	using namespace SceneCapture;

	template <class Entries>
	void SceneMirror::EraseUnused(Entries& a_entries, const void* a_key)
	{
		const auto it = a_entries.find(a_key);
		if (it == a_entries.end() || it->second.uses)
			return;
		if constexpr (std::is_same_v<Entries, decltype(properties)>)
			IndexMaterial(a_key, it->second.record.material, nullptr);
		recordsLetGo.push_back(a_key);
		a_entries.erase(it);
	}

	void SceneMirror::ReleaseUses(const GeometryRecord& a_geometry)
	{
		auto release = [this](auto& a_entries, const void* a_key) {
			if (auto* entry = a_key ? EntryOf(a_entries, a_key) : nullptr) {
				--entry->uses;
				EraseUnused(a_entries, a_key);
			}
		};
		release(properties, a_geometry.property);
		release(properties, a_geometry.layerProperty);
		release(alphas, a_geometry.alpha);
	}

	void SceneMirror::Prepare(const Records& a_records, RecordType a_type, std::uint32_t a_frame, Prepared& a_out)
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
		switch (a_type) {
		case RecordType::Node:
			copy(a_records.nodes, a_out.nodes);
			break;
		case RecordType::Geometry:
			copy(a_records.geometries, a_out.geometries);
			break;
		case RecordType::Property:
			copy(a_records.properties, a_out.properties);
			break;
		default:
			copy(a_records.alphas, a_out.alphas);
			break;
		}
	}

	void SceneMirror::Apply(const Records& a_records, Prepared* a_prepared)
	{
		++writes;
		ApplyCapture(a_records, a_prepared);
		if (!a_records.sequence)
			return;
		// No kept update is newer than what it read.
		if (a_records.sequence >= recentNewest)
			return;
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Replay");
		for (const auto& n : a_records.nodes)
			Replay(RecordType::Node, n.key, a_records.sequence);
		// Replayed with its geometry, which goes on with the geometry's later updates itself.
		if (!replaying)
			for (const auto& g : a_records.geometries)
				Replay(RecordType::Geometry, g.key, a_records.sequence);
		for (const auto& p : a_records.properties)
			Replay(RecordType::Property, p.key, a_records.sequence);
		for (const auto& a : a_records.alphas)
			Replay(RecordType::Alpha, a.key, a_records.sequence);
	}

	void SceneMirror::NoteChange(const void* a_key, RecordType a_type, std::uint32_t a_fields)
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
		// A record a newer capture took stays. Two loader threads can capture one shared property and push the older capture last.
		const std::uint64_t sequence = a_records.sequence;
		auto take = [&](auto& a_record, const auto& a_captured, auto* a_ready) {
			using Record = std::decay_t<decltype(a_record)>;
			if (a_record.key && a_record.sequence > sequence)
				return;
			if constexpr (!std::is_same_v<Record, NodeRecord>)
				if (a_record.key)
					NoteChange(a_captured.key, std::is_same_v<Record, PropertyRecord> ? RecordType::Property : RecordType::Alpha, a_record.Differ(a_captured));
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
			if (const auto* held = Geometry(g.key); held && held->sequence > sequence)
				continue;
			// Count the new record's uses before dropping the old one's, so a property both name keeps its record.
			for (const void* key : { g.property, g.layerProperty })
				if (key)
					++properties[key].uses;
			if (g.alpha)
				++alphas[g.alpha].uses;
			auto [it, inserted] = geometries.try_emplace(g.key);
			const void* meshBefore = it->second.rendererData;
			if (!inserted) {
				NoteChange(g.key, RecordType::Geometry, it->second.Differ(g));
				ReleaseUses(it->second);
				if (it->second.skin && it->second.skin != g.skin)
					UnlinkSkin(it->second.skin, g.key);
			}
			if (a_prepared)
				it->second = std::move(a_prepared->geometries[i]);
			else
				it->second = g;
			it->second.sequence = a_records.sequence;
			meshHolders.Move(g.key, meshBefore, it->second.rendererData);
			if (g.skin) {
				LinkSkin(g.skin, g.key);
				ShareSkinPartition(g.key, sequence);
			}
		}
		// Each property or alpha comes with its geometry, so only this capture's keys can be uncounted.
		for (const auto& p : a_records.properties)
			EraseUnused(properties, p.key);
		if (sequence && !materialValues.empty())
			for (const auto& p : a_records.properties)
				if (const auto* record = Property(p.key); record && record->sequence == sequence)
					TakeKeptMaterialValues(p.key, sequence);
		for (const auto& a : a_records.alphas)
			EraseUnused(alphas, a.key);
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
		if (const auto* geometry = Geometry(a_key))
			return geometry->sequence > a_sequence;
		const auto* node = Node(a_key);
		return node && node->sequence > a_sequence;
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
			// A newer capture took it, and no entry names it.
			if (CapturedAfter(key, a_sequence))
				continue;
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
		auto* parent = EntryOf(nodes, a_parent);
		if (!parent)
			return;
		auto& children = parent->children;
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
				ReleaseUses(it->second);
				if (it->second.skin)
					UnlinkSkin(it->second.skin, geometry);
				meshHolders.Move(geometry, it->second.rendererData, nullptr);
				geometries.erase(it);
			}
			if (nodes.erase(geometry))
				recordsLetGo.push_back(geometry);
		}
		for (const void* node : a_subtree.nodes)
			if (nodes.erase(node))
				recordsLetGo.push_back(node);
		detachedGeometries.insert(detachedGeometries.end(), a_subtree.geometries.begin(), a_subtree.geometries.end());
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorDetached{ a_subtree.geometries });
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
		// The RTTI is static data, so its name is safe to read.
		const auto* rtti = static_cast<const RE::NiRTTI*>(root->rtti);
		// Lights leave by ShadowSceneNode's queued removal and cameras likewise, through no hooked function. DCLF draws neither.
		if (rtti && rtti->name && std::string_view(rtti->name).starts_with("Ni") &&
			(std::string_view(rtti->name).ends_with("Light") || std::string_view(rtti->name) == "NiCamera")) {
			Detach(a_key, subtree, 0);
			return;
		}
		++evictions;
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorEvicted{ a_key, rtti ? rtti->name : nullptr, records, a_what });
		if (firstEviction.empty()) {
			std::size_t depth = 0;
			for (const void* at = root->parent; at && depth < 64; at = Node(at) ? Node(at)->parent : nullptr)
				++depth;
			firstEviction = fmt::format("{} held as a {} {} deep (capture {}, {} records under it), now {}", a_key, rtti && rtti->name ? rtti->name : "?", depth,
				root->sequence, records, a_what);
		}
		Detach(a_key, subtree, 0);
	}

	RecordKey SceneMirror::TypeOf(const SceneCapture::Update& a_update)
	{
		return std::visit(
			[&](const auto& a_record) -> RecordKey {
				using T = std::decay_t<decltype(a_record)>;
				if constexpr (std::is_same_v<T, NodeRecord>)
					return { RecordType::Node, a_record.key };
				else if constexpr (std::is_same_v<T, GeometryRecord>)
					return { RecordType::Geometry, a_record.key };
				else if constexpr (std::is_same_v<T, PropertyRecord>)
					return { RecordType::Property, a_record.key };
				else
					return { RecordType::Alpha, a_record.key };
			},
			a_update.record);
	}

	void SceneMirror::BeginBatch(std::uint64_t a_floor)
	{
		++batch;
		const std::uint64_t settled = std::exchange(floor, a_floor);
		meshHolders.Settle(settled);
		std::erase_if(left, [settled](const auto& a_left) { return a_left.second < settled; });
		if (left.empty())
			leftNewest = 0;
		std::erase_if(skinsLeft, [&](const void* a_skin) {
			const auto it = geometriesBySkin.find(a_skin);
			if (it == geometriesBySkin.end() || !it->second.geometries.empty())
				return true;
			if (it->second.sequence >= settled)
				return false;
			geometriesBySkin.erase(it);
			return true;
		});
		std::erase_if(materialValues, [settled](const auto& a_kept) { return std::max(a_kept.second.surface.sequence, a_kept.second.diffuse.sequence) < settled; });
		while (!recent.empty() && recent.front().batch + 2 < batch && recent.front().update.sequence < settled) {
			if (const auto it = recentLast.find(recent.front().key); it != recentLast.end() && it->second == recentBase)
				recentLast.erase(it);
			recent.pop_front();
			++recentBase;
		}
		if (recent.empty())
			recentNewest = 0;
	}

	void SceneMirror::MeshReleased(const void* a_mesh, std::uint64_t a_sequence)
	{
		if (!meshHolders.On())
			meshHolders.Start([this](auto&& a_add) {
				for (const auto& [key, record] : geometries)
					a_add(key, record.rendererData);
			});
		meshHolders.Release(a_mesh, a_sequence);
	}

	void SceneMirror::Remember(std::uintptr_t a_key, SceneCapture::Update&& a_update)
	{
		const std::uint64_t index = recentBase + recent.size();
		const auto [it, inserted] = recentLast.try_emplace(a_key, index);
		const std::uint64_t previous = inserted ? ~0ull : std::exchange(it->second, index);
		recentNewest = std::max(recentNewest, a_update.sequence);
		recent.push_back(Recent{ batch, a_key, previous, std::move(a_update) });
	}

	RecordKey SceneMirror::Update(const SceneCapture::Update& a_update)
	{
		SceneCapture::Update copy = a_update;
		return UpdateTaking(copy);
	}

	RecordKey SceneMirror::UpdateTaking(SceneCapture::Update& a_update)
	{
		++writes;
		const auto [type, key] = TypeOf(a_update);
		const auto* named = std::get_if<GeometryRecord>(&a_update.record);
		const void* skin = named && !key ? named->skin : nullptr;
		RecordKey result{ type, nullptr };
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
			kept.hiddenEvent = a_update.hiddenEvent;
			kept.child = a_update.child;
			kept.childSlot = a_update.childSlot;
			const std::uint64_t sequence = kept.sequence;
			Remember(Key(object, type), std::move(kept));
			// Two threads can push their writes of one object in the other order. The newer value stays.
			if (sequence && sequence < recentNewest) {
				if (!skin)
					Replay(type, object, sequence);
				for (const void* sharer : sharers)
					Replay(RecordType::Geometry, sharer, sequence);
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

	void SceneMirror::Replay(RecordType a_type, const void* a_key, std::uint64_t a_after)
	{
		std::vector<const SceneCapture::Update*> later;
		Later(Key(a_key, a_type), a_after, later);
		// Updates of a skin at an address a geometry had before, and the other way round, are not this object's.
		std::erase_if(later, [&](const auto* a_update) { return TypeOf(*a_update).key != a_key; });
		if (a_type == RecordType::Geometry) {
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
				Later(Key(skin, RecordType::Geometry), a_after, later);
			later.erase(std::remove_if(later.begin() + static_cast<std::ptrdiff_t>(own), later.end(), [](const auto* a_update) { return TypeOf(*a_update).key != nullptr; }),
				later.end());
		}
		if (later.empty())
			return;
		// A later update may have been pushed first, so apply them in sequence order.
		std::ranges::reverse(later);
		std::ranges::stable_sort(later, {}, [](const auto* a_update) { return a_update->sequence; });
		const bool outer = std::exchange(replaying, true);
		for (const auto* update : later) {
			if (TypeOf(*update).key)
				UpdateRecord(*update);
			else
				UpdateSharer(*update, a_key);
		}
		replaying = outer;
	}

	RecordKey SceneMirror::UpdateRecord(const SceneCapture::Update& a_update)
	{
		auto [type, key] = TypeOf(a_update);
		bool held = false;
		std::visit(
			[&](const auto& a_record) {
				using T = std::decay_t<decltype(a_record)>;
				auto assign = [&](T& a_held) {
					held = true;
					// Written before the record's capture started, so the capture already has it and may hold newer values.
					if (a_update.sequence && a_update.sequence < a_held.sequence) {
						++stale;
						return;
					}
					if constexpr (!std::is_same_v<T, NodeRecord>)
						if (!a_update.leaf) {
							std::uint32_t written = a_update.fields;
							if constexpr (std::is_same_v<T, GeometryRecord>)
								written |= (written & GeometryRecord::kSkin) ? GeometryRecord::kDismember : 0u;  // the skin's flags come with it
							NoteChange(key, type, a_held.Differ(a_record) & written);
						}
					if (!a_update.leaf)
						a_held.Assign(a_record, a_update.child ? a_update.fields & ~NodeRecord::kChildren : a_update.fields);
					if constexpr (std::is_same_v<T, NodeRecord>) {
						if (a_update.child)
							EditChild(a_held, a_update);
						if (a_update.fields & NodeRecord::kHidden)
							a_held.hiddenSequence = (std::max)(a_held.hiddenSequence, a_update.sequence);
					}
				};
				if constexpr (std::is_same_v<T, NodeRecord>) {
					auto* record = EntryOf(nodes, key);
					if (!record)
						return;
					const auto selected = SelectionOf(*record);
					assign(*record);
					if ((a_update.fields & NodeRecord::kSwitch) && selected != SelectionOf(*record))
						switchesSelected.push_back(key);
				} else if constexpr (std::is_same_v<T, GeometryRecord>) {
					auto* record = EntryOf(geometries, key);
					if (!record)
						return;
					const void* skinBefore = record->skin;
					const void* meshBefore = record->rendererData;
					assign(*record);
					// RaceMenu stores a cloned skin instance straight into an overlay, so a skin update moves the lookup.
					if (!a_update.leaf && record->skin != skinBefore) {
						if (skinBefore)
							UnlinkSkin(skinBefore, key);
						if (record->skin)
							LinkSkin(record->skin, key);
					}
					meshHolders.Move(key, meshBefore, record->rendererData);
					if (!a_update.leaf && (a_update.fields & GeometryRecord::kSkin))
						ShareSkinPartition(key, a_update.sequence);
				} else if constexpr (std::is_same_v<T, PropertyRecord>) {
					auto* entry = EntryOf(properties, key);
					if (!entry)
						return;
					const void* materialBefore = entry->record.material;
					assign(entry->record);
					IndexMaterial(key, materialBefore, entry->record.material);
					// An older update brought older values of the material, or another material that was written since.
					constexpr std::uint32_t kMaterialFields = PropertyRecord::kMaterial | PropertyRecord::kMaterialAlpha | PropertyRecord::kMaterialOther;
					if (!a_update.leaf && (a_update.fields & kMaterialFields) && a_update.sequence && a_update.sequence >= entry->record.sequence)
						TakeKeptMaterialValues(key, a_update.sequence);
				} else if (auto* entry = EntryOf(alphas, key)) {
					assign(entry->record);
				}
			},
			a_update.record);
		if (!held) {
			++updatesUnheld;
			return { type, nullptr };
		}
		if (a_update.leaf && !(a_update.sequence && type == RecordType::Geometry && geometries.contains(key) && a_update.sequence < geometries.find(key)->second.sequence))
			Apply(*a_update.leaf);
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
			skinsLeft.push_back(a_skin);
	}

	void SceneMirror::ShareSkinPartition(const void* a_key, std::uint64_t a_sequence)
	{
		auto* taken = EntryOf(geometries, a_key);
		if (!taken || !taken->skinPartition || taken->ownBuffers)
			return;
		auto* sharers = EntryOf(geometriesBySkin, taken->skin);
		if (!sharers)
			return;
		auto give = [&](GeometryRecord& a_to) {
			a_to.skinPartition = sharers->partition;
			a_to.skinData = sharers->data;
			a_to.boneCount = sharers->boneCount;
			a_to.mesh = sharers->mesh;
			NoteChange(a_to.key, RecordType::Geometry, GeometryRecord::kSkin);
		};
		const bool same = taken->skinPartition == sharers->partition;
		if (a_sequence < sharers->sequence) {
			if (!same)
				give(*taken);
			return;
		}
		sharers->partition = taken->skinPartition;
		sharers->data = taken->skinData;
		sharers->boneCount = taken->boneCount;
		sharers->mesh = taken->mesh;
		sharers->sequence = a_sequence;
		if (same)
			return;
		for (const void* key : sharers->geometries)
			if (auto* to = EntryOf(geometries, key); to && to->skinPartition != sharers->partition && !to->ownBuffers)
				give(*to);
	}

	std::vector<const void*> SceneMirror::GeometriesOfSkin(const void* a_skin) const
	{
		const auto* sharers = EntryOf(geometriesBySkin, a_skin);
		return sharers ? sharers->geometries : std::vector<const void*>{};
	}

	std::vector<const void*> SceneMirror::PropertiesOfMaterial(const void* a_material) const
	{
		const auto* keys = EntryOf(propertiesByMaterial, a_material);
		return keys ? *keys : std::vector<const void*>{};
	}

	void SceneMirror::WriteMaterial(const void* a_material, const MaterialValues& a_values)
	{
		++writes;
		auto& kept = materialValues[a_material];
		MaterialValues newer;
		if (a_values.surface.sequence > kept.surface.sequence)
			newer.surface = kept.surface = a_values.surface;
		if (a_values.diffuse.sequence > kept.diffuse.sequence)
			newer.diffuse = kept.diffuse = a_values.diffuse;
		const auto [first, last] = std::minmax(newer.surface.sequence, newer.diffuse.sequence);
		if (!last)
			return;
		const std::uint64_t oldest = first ? first : last;
		for (const void* key : PropertiesOfMaterial(a_material)) {
			TakeMaterialValues(key, newer, 0);
			if (oldest < recentNewest)
				Replay(RecordType::Property, key, oldest);
		}
	}

	void SceneMirror::TakeKeptMaterialValues(const void* a_property, std::uint64_t a_after)
	{
		const auto* record = Property(a_property);
		const auto kept = record && record->material ? materialValues.find(record->material) : materialValues.end();
		if (kept != materialValues.end())
			TakeMaterialValues(a_property, kept->second, a_after);
	}

	void SceneMirror::TakeMaterialValues(const void* a_property, const MaterialValues& a_values, std::uint64_t a_after)
	{
		const auto it = properties.find(a_property);
		if (it == properties.end())
			return;
		auto& record = it->second.record;
		// A record or an update numbered later read the material itself.
		const std::uint64_t after = std::max(a_after, record.sequence);
		std::uint32_t fields = 0;
		if (const auto& surface = a_values.surface; surface.sequence > after) {
			if (std::bit_cast<std::uint32_t>(record.materialAlpha) != std::bit_cast<std::uint32_t>(surface.alpha))
				fields |= PropertyRecord::kMaterialAlpha;
			if (record.emptyOverlay != surface.emptyOverlay)
				fields |= PropertyRecord::kMaterialOther;
			record.materialAlpha = surface.alpha;
			record.emptyOverlay = surface.emptyOverlay;
		}
		if (const auto& diffuse = a_values.diffuse; diffuse.sequence > after && record.diffuseView != diffuse.view.get()) {
			fields |= PropertyRecord::kMaterialOther;
			record.diffuseView = diffuse.view.get();
			record.diffuseHeld = diffuse.view;
		}
		NoteChange(a_property, RecordType::Property, fields);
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
