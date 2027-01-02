#pragma once

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Scene/Model/MeshHolders.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <deque>
#include <span>
#include <string>
#include <utility>

namespace DCLF
{
	namespace Diagnostics
	{
		struct SceneView;
	}
}

namespace SceneRenderer
{
	/** @brief The low bits of SceneMirror::Key, and the row of the counters by kind. */
	enum class RecordType : std::uint8_t
	{
		Node,
		Geometry,
		Property,
		Alpha,
		Count
	};

	struct RecordKey
	{
		RecordType type;
		const void* key = nullptr;
	};

	/** @brief a_map's entry for a_key, or null. */
	template <class Map>
	auto* EntryOf(Map& a_map, const void* a_key)
	{
		const auto it = a_map.find(a_key);
		return it != a_map.end() ? &it->second : nullptr;
	}

	/**
	 * @brief The coordinator's copy of the engine's scene, built from the hooks' records in event order. Only ApplyEvents writes it, and pool
	 * evaluations read it between writes. CS_DCLF_PARITY checks it against live captures.
	 */
	class SceneMirror
	{
		friend struct DCLF::Diagnostics::SceneView;

	public:
		using KeySet = ankerl::unordered_dense::set<const void*>;
		using FieldMap = ankerl::unordered_dense::map<std::uintptr_t, std::uint32_t>;
		static std::uintptr_t Key(const void* a_object, RecordType a_type) { return reinterpret_cast<std::uintptr_t>(a_object) | std::to_underlying(a_type); }
		static RecordKey TypeOfKey(std::uintptr_t a_key) { return { static_cast<RecordType>(a_key & 3u), reinterpret_cast<const void*>(a_key & ~std::uintptr_t{ 3 }) }; }
		/** @brief The key is null when the update names a skin alone. */
		static RecordKey TypeOf(const SceneCapture::Update& a_update);

		/** @brief Records copied off the lane, for Apply to move in. */
		struct Prepared
		{
			std::vector<SceneCapture::NodeRecord> nodes;
			std::vector<SceneCapture::GeometryRecord> geometries;
			std::vector<SceneCapture::PropertyRecord> properties;
			std::vector<SceneCapture::AlphaRecord> alphas;
		};
		/** @brief Pure. Any thread, in any order. */
		static void Prepare(const SceneCapture::Records& a_records, RecordType a_type, std::uint32_t a_frame, Prepared& a_out);
		/** @brief Newest wins. */
		void Apply(const SceneCapture::Records& a_records, Prepared* a_prepared = nullptr);
		/** @brief The nodes and geometries. */
		std::size_t RecordCount() const { return nodes.size() + geometries.size(); }
		struct Subtree
		{
			std::vector<RE::BSGeometry*> geometries;  // never dereferenced
			std::vector<const void*> nodes;
		};
		/**
		 * @brief The records at and under a_root that its detach numbered a_sequence takes, or 0 for all. A record captured after the hook stays
		 * with what is under it, since its object came back before a held detach arrived. So does one that names another parent.
		 */
		Subtree Below(const void* a_root, std::uint64_t a_sequence) const;
		/** @brief a_subtree is from Below. */
		void Detach(const void* a_root, const Subtree& a_subtree, std::uint64_t a_sequence);
		/** @brief Erased by a detach or an eviction since the last call. */
		std::vector<RE::BSGeometry*> TakeDetachedGeometries() { return std::exchange(detachedGeometries, {}); }
		/**
		 * @brief Children that no record lists although theirs still names the parent: taken out of a subtree outside the world, which came back
		 * without them, so no detach comes. Each has the number of the capture that dropped it, and is named once every older detach has been
		 * applied. a_round counts the pushes of the held detaches. Also, at once, the objects a capture brought back after a newer detach of
		 * theirs, with the detach's number.
		 */
		std::vector<std::pair<const void*, std::uint64_t>> TakeOrphans(std::uint64_t a_round);
		/** @brief False for a_sequence 0. */
		bool CapturedAfter(const void* a_key, std::uint64_t a_sequence) const;
		/**
		 * @brief For an object an event names attached out of the world: it left by no detach a hook saw, or its memory holds another object.
		 * Its record and every one under it go.
		 */
		void Evict(const void* a_key, std::string_view a_what);
		/**
		 * @brief Returns a null key when the mirror holds no record, and for an update that names a skin alone, which goes to every geometry on
		 * it. Updates apply in the order of their numbers however they are pushed.
		 */
		RecordKey Update(const SceneCapture::Update& a_update);
		/** @brief Moves a_update's record into the replay log. The rest of it stays for other readers. */
		RecordKey UpdateTaking(SceneCapture::Update& a_update);
		/** @brief A copy, since an update may change the set. */
		std::vector<const void*> PropertiesOfMaterial(const void* a_material) const;
		/** @brief Each part has the number of its read, or 0 when it is not given. */
		struct MaterialValues
		{
			struct Surface
			{
				float alpha = 1.0f;
				bool emptyOverlay = false;
				std::uint64_t sequence = 0;
			} surface;
			struct Diffuse
			{
				winrt::com_ptr<ID3D11ShaderResourceView> view;
				std::uint64_t sequence = 0;
			} diffuse;
		};
		/**
		 * @brief A material written in place. Its properties cache the values without an event of their own, so their records take them here.
		 * Kept for older records still to come, since an attach's capture can be applied after the material's.
		 */
		void WriteMaterial(const void* a_material, const MaterialValues& a_values);
		bool MaterialInUse(const void* a_material) const { return propertiesByMaterial.contains(a_material); }
		/** @brief The materials whose last naming property went since the last call. */
		std::vector<const void*> TakeMaterialsLetGo() { return std::exchange(materialsLetGo, {}); }
		/** @brief The keys whose record went since the last call. */
		std::vector<const void*> TakeRecordsLetGo() { return std::exchange(recordsLetGo, {}); }
		/**
		 * @brief The fields that changed value since the last call in geometry, property and alpha records the mirror already held, by
		 * Key(object, type). Node changes have events of their own.
		 */
		FieldMap TakeChanges() { return std::exchange(changes, {}); }
		/** @brief Switches that selected another child since the last call, or whose selected child became or ceased to be current. */
		std::vector<const void*> TakeSwitchesSelected() { return std::exchange(switchesSelected, {}); }
		bool Recorded(const void* a_key) const { return nodes.contains(a_key) || properties.contains(a_key) || alphas.contains(a_key); }
		template <class F>
		void ForEachGeometryKey(F&& a_visit) const
		{
			for (const auto& [key, record] : geometries)
				a_visit(key);
		}
		/** @brief A copy, since an update may change the set. */
		std::vector<const void*> GeometriesOfSkin(const void* a_skin) const;
		/** @brief The updates kept for captures still to come. */
		std::size_t KeptUpdates() const { return recent.size(); }
		/** @brief The newest detach of any of a_keys numbered after a_sequence, or 0. */
		std::uint64_t LeftAfter(std::span<const void* const> a_keys, std::uint64_t a_sequence) const;
		/** @brief Forgets the updates and detaches no capture still to come can need. All numbers below a_floor are in this batch or an earlier one. */
		void BeginBatch(std::uint64_t a_floor);

		/** @brief A plugin released a_mesh: the geometries whose records name it go to TakeMeshHolders. */
		void MeshReleased(const void* a_mesh, std::uint64_t a_sequence);
		/** @brief Since the last call. Compare their live mesh with the record's. */
		std::vector<const void*> TakeMeshHolders() { return meshHolders.Take(); }

		const SceneCapture::NodeRecord* Node(const void* a_key) const { return EntryOf(nodes, a_key); }
		/** @brief A read after the number a_sequence found the recorded hidden bit, so an older read counts no more. */
		void HiddenBitSeen(const void* a_key, std::uint64_t a_sequence)
		{
			if (auto* record = EntryOf(nodes, a_key))
				record->hiddenSequence = (std::max)(record->hiddenSequence, a_sequence);
		}
		const void* Parent(const void* a_key) const
		{
			const auto* record = Node(a_key);
			return record ? record->parent : nullptr;
		}
		const SceneCapture::GeometryRecord* Geometry(const void* a_key) const { return EntryOf(geometries, a_key); }
		const SceneCapture::PropertyRecord* Property(const void* a_key) const { return RecordOf(properties, a_key); }
		const SceneCapture::AlphaRecord* Alpha(const void* a_key) const { return RecordOf(alphas, a_key); }
		SceneCapture::LeafView Leaf(const void* a_key) const;
		/** @brief Never reset. Pool evaluations assert that it stands still. */
		std::uint64_t Writes() const { return writes; }

		/**
		 * @brief A LOD gate keeps its incoming root's kHidden set until a LOD drain after the flip, so the hidden test ignores that bit. Not in the record, which
		 * captures replace whole and the parity compares.
		 */
		void SetGated(const void* a_key, bool a_gated)
		{
			++writes;
			if (a_gated)
				gated.insert(a_key);
			else
				gated.erase(a_key);
		}
		bool Gated(const void* a_key) const { return !gated.empty() && gated.contains(a_key); }
		const auto& Gated() const { return gated; }

		static constexpr std::array<const char*, 4> kTypeNames{ "node", "geometry", "property", "alpha" };
		template <class Record>
		static std::string Fields(std::uint32_t a_fields)
		{
			std::string text;
			for (std::uint32_t f = 0; f < Record::kFieldCount; ++f)
				if (a_fields & (1u << f))
					text += fmt::format("{}{}", text.empty() ? "" : "+", Record::kFieldNames[f]);
			return text;
		}
		static constexpr std::size_t kTypes = std::to_underlying(RecordType::Count);

	private:
		template <class T>
		struct Counted
		{
			T record;
			std::uint32_t uses = 0;
		};
		/** @brief Erases a_key's record when no geometry uses it. */
		template <class Entries>
		void EraseUnused(Entries& a_entries, const void* a_key);
		/** @brief The geometry's record goes or is replaced, and with it its uses of its property, layer property and alpha. */
		void ReleaseUses(const SceneCapture::GeometryRecord& a_geometry);
		template <class T>
		static const T* RecordOf(const ankerl::unordered_dense::map<const void*, Counted<T>>& a_entries, const void* a_key)
		{
			const auto* entry = EntryOf(a_entries, a_key);
			return entry ? &entry->record : nullptr;
		}
		void ApplyCapture(const SceneCapture::Records& a_records, Prepared* a_prepared);

		ankerl::unordered_dense::map<const void*, SceneCapture::NodeRecord> nodes;
		ankerl::unordered_dense::map<const void*, SceneCapture::GeometryRecord> geometries;
		ankerl::unordered_dense::map<const void*, Counted<SceneCapture::PropertyRecord>> properties;
		ankerl::unordered_dense::map<const void*, Counted<SceneCapture::AlphaRecord>> alphas;
		FieldMap changes;
		void NoteChange(const void* a_key, RecordType a_type, std::uint32_t a_fields);
		// RaceMenu's overlays share their base's skin instance, so a skin's update goes to every geometry on it.
		struct Sharers
		{
			std::vector<const void*> geometries;
			// What the newest record took from the skin, and that record's number. Kept here, since its geometry can leave before an older capture
			// of another one arrives.
			const void* partition = nullptr;
			const void* data = nullptr;
			std::uint32_t boneCount = 0;
			std::shared_ptr<const SkinMesh> mesh;
			std::uint64_t sequence = 0;
		};
		ankerl::unordered_dense::map<const void*, Sharers> geometriesBySkin;
		// Skins whose last geometry left. Their entries stay while an older capture may still arrive.
		std::vector<const void*> skinsLeft;
		/** @brief RaceMenu replaces a skin's partition with no event for each geometry, so the newest one a record took goes to them all. */
		void ShareSkinPartition(const void* a_key, std::uint64_t a_sequence);
		void LinkSkin(const void* a_skin, const void* a_key);
		void UnlinkSkin(const void* a_skin, const void* a_key);
		MeshHolders meshHolders;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> propertiesByMaterial;
		std::vector<const void*> materialsLetGo;
		std::vector<const void*> recordsLetGo;
		std::vector<const void*> switchesSelected;
		std::vector<RE::BSGeometry*> detachedGeometries;
		struct Dropped
		{
			const void* child = nullptr;
			const void* parent = nullptr;
			std::uint64_t sequence = 0;
			std::uint64_t round = 0;  // the first TakeOrphans that saw it, else 0
		};
		std::vector<Dropped> dropped;
		void NoteDropped(const SceneCapture::NodeRecord& a_before, const SceneCapture::NodeRecord& a_after, std::uint64_t a_sequence);
		/** @brief Only if the child's own record still names the node. */
		void EditChild(SceneCapture::NodeRecord& a_record, const SceneCapture::Update& a_update);
		void Unlist(const void* a_parent, const void* a_child);
		// The newest detach of each detached root, kept while an older capture may still arrive.
		ankerl::unordered_dense::map<const void*, std::uint64_t> left;
		std::uint64_t leftNewest = 0;
		std::vector<std::pair<const void*, std::uint64_t>> returned;  // captured, but applied after a newer detach
		std::uint64_t floor = 0;
		void IndexMaterial(const void* a_property, const void* a_before, const void* a_after);
		ankerl::unordered_dense::map<const void*, MaterialValues> materialValues;
		/** @brief The parts newer than the property's record and numbered after a_after. */
		void TakeMaterialValues(const void* a_property, const MaterialValues& a_values, std::uint64_t a_after);
		void TakeKeptMaterialValues(const void* a_property, std::uint64_t a_after);
		// The updates a capture still to come may be older than, replayed onto it. Each entry links to the previous one of its key.
		struct Recent
		{
			std::uint64_t batch = 0;
			std::uintptr_t key = 0;
			std::uint64_t previous = ~0ull;
			SceneCapture::Update update;
		};
		std::deque<Recent> recent;
		std::uint64_t recentBase = 0;
		std::uint64_t recentNewest = 0;
		ankerl::unordered_dense::map<std::uintptr_t, std::uint64_t> recentLast;
		void Remember(std::uintptr_t a_key, SceneCapture::Update&& a_update);
		/** @brief Newest first. */
		void Later(std::uintptr_t a_key, std::uint64_t a_after, std::vector<const SceneCapture::Update*>& a_out) const;
		std::uint64_t batch = 0;
		std::uint64_t writes = 0;
		KeySet gated;
		bool replaying = false;
		RecordKey UpdateRecord(const SceneCapture::Update& a_update);
		/** @brief a_geometry takes a skin's update if it still has that skin and draws by it. */
		void UpdateSharer(const SceneCapture::Update& a_update, const void* a_geometry);
		/** @brief Applies the updates of a_key, and of a geometry's skin, that are numbered after a_after, in order. */
		void Replay(RecordType a_type, const void* a_key, std::uint64_t a_after);
		// For the report, whether the hooks cover the engine: updates to objects with no record, and those older than their record's capture.
		std::uint64_t updatesUnheld = 0, stale = 0;
		std::uint64_t evictions = 0;  // of what no detach a hook saw took out of the world
		std::string firstEviction;
	};

	/**
	 * @brief Depth first, a_root included, as ForEachLive. True when a key had no record, which is passed over. So is a child whose record names
	 * another parent: a capture from before a move can arrive after it, and then lists the child in the old place too.
	 */
	template <class State, class Visit>
	bool ForEachMirror(const SceneMirror& a_mirror, const void* a_root, State a_state, Visit&& a_visit)
	{
		bool missing = false;
		struct Entry
		{
			const void* key;
			const void* parent;  // that listed it, null for the root
			State state;
		};
		std::vector<Entry> stack;
		stack.push_back({ a_root, nullptr, std::move(a_state) });
		while (!stack.empty()) {
			auto [key, parent, state] = std::move(stack.back());
			stack.pop_back();
			const auto* record = a_mirror.Node(key);
			if (!record) {
				missing = true;
				continue;
			}
			if (parent && record->parent != parent)
				continue;
			State below = state;
			const Engine::Walk walk = Engine::Detail::Answer(a_visit, key, *record, std::as_const(state), below);
			if (walk == Engine::Walk::Stop)
				return missing;
			if (walk == Engine::Walk::Skip)
				continue;
			for (const void* child : record->children)
				if (child)
					stack.push_back({ child, key, below });
		}
		return missing;
	}

	template <class Visit>
	bool ForEachMirror(const SceneMirror& a_mirror, const void* a_root, Visit&& a_visit)
	{
		return ForEachMirror(
			a_mirror, a_root, std::uint8_t{ 0 },
			[&](const void* a_key, const SceneCapture::NodeRecord& a_record, std::uint8_t, std::uint8_t&) { return Engine::Detail::Answer(a_visit, a_key, a_record); });
	}
}
