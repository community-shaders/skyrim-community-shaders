// The simulation publication's scene family: the placement rows' other half, kept from events and composed at the lane's seal. See
// ScenePublish.h and docs/development/plans/snapevent.md.

#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Publication.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>

namespace DCLF::ScenePublish
{
	namespace
	{
		using Simulation::Publication::Family;

		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			auto at = a_max.load(std::memory_order_relaxed);
			while (at < a_value && !a_max.compare_exchange_weak(at, a_value, std::memory_order_relaxed)) {}
		}

		// ---- The records: the other half's inputs, written by the events on their threads ----

		// The order of writes to a record: taken before the values are read, so a slow read never comes out newest.
		std::atomic<std::uint64_t> g_seq{ 0 };
		std::uint64_t NextSeq() { return g_seq.fetch_add(1, std::memory_order_acq_rel) + 1; }
		// Observe's diagnostics: what is publishing bounds on this thread (2 a writer's publish, 3 the particles job's end, 0 a root update).
		thread_local std::uint8_t t_boundSource = 2;

		/** @brief A watched node: its world bound and, for a BSFadeNode, its fade values. */
		struct NodeValues
		{
			float bound[4]{ 0.0f, 0.0f, 0.0f, -1.0f };  // worldBound centre and radius
			float currentFade = 1.0f;                     // BSFadeNode +0x130
			std::uint8_t lodType = 0;                     // BSFadeNode +0x153
			bool ignoreFade = false;                      // kIgnoreFade
			// Observe's diagnostics: who wrote the bound last (1 a watch, 2 a publish, 3 the particles job's end, 0 a root update) and on which thread.
			std::uint8_t boundSource = 0;
			std::uint32_t boundThread = 0;
		};
		/** @brief A watched shader property. */
		struct PropertyValues
		{
			std::uint64_t flags = 0;
			const void* fadeNode = nullptr;
			float materialAlpha = 1.0f;  // a Lighting property's material alpha
			bool lighting = false;
		};
		struct AlphaValues
		{
			std::uint16_t flags = 0;
		};
		/** @brief A watched geometry's properties: shader, alpha and the layer (LayerPropertyOf). */
		struct GeometryValues
		{
			const void* property = nullptr;
			const void* alpha = nullptr;
			const void* layer = nullptr;
		};

		/**
		* @brief Records of one kind, by key, in shards. A record exists only while the family watches its key (Watch), so the events of
		* the rest of the scene cost a lookup. A write applies when its order is newer and marks the key dirty for the next compose.
		*/
		template <class V>
		class Records
		{
		public:
			struct Record
			{
				V values;
				std::uint64_t seq = 0;   // the newest write's order (0: none yet)
				std::uint64_t kept = 0;  // the newest kept set that watched it
			};

			/** @brief Makes the record exist. True when it is new. */
			bool Watch(const void* a_key, std::uint64_t a_kept)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				auto [it, added] = shard.map.try_emplace(a_key);
				it->second.kept = (std::max)(it->second.kept, a_kept);
				return added;
			}

			/** @brief a_write(values) when the key is watched and a_seq newer than the record's. a_fade marks it fade-dirty. */
			template <class F>
			bool Write(const void* a_key, std::uint64_t a_seq, F&& a_write, bool a_fade = false)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end() || it->second.seq > a_seq)
					return false;
				it->second.seq = a_seq;
				if (!a_write(it->second.values))
					return true;
				(a_fade ? shard.fadeDirty : shard.dirty).push_back(a_key);
				return true;
			}

			/**
			* @brief a_write(values) when the key is watched, under the record's lock and newest by definition: for a value a_write reads live
			* itself, so two publishers of one value write in the order they read it.
			*/
			template <class F>
			bool Refresh(const void* a_key, F&& a_write, bool a_fade = false)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end())
					return false;
				it->second.seq = NextSeq();
				if (a_write(it->second.values))
					(a_fade ? shard.fadeDirty : shard.dirty).push_back(a_key);
				return true;
			}

			bool Watched(const void* a_key)
			{
				auto& shard = ShardOf(a_key);
				const std::shared_lock lock(shard.lock);
				return shard.map.contains(a_key);
			}

			/** @brief The record's values. False when not watched or never written. */
			bool Get(const void* a_key, V& a_out)
			{
				auto& shard = ShardOf(a_key);
				const std::shared_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end() || !it->second.seq)
					return false;
				a_out = it->second.values;
				return true;
			}

			/** @brief Takes the dirty keys (a_all) or only the fade-dirty ones. */
			void TakeDirty(std::vector<const void*>& a_out, bool a_all)
			{
				for (auto& shard : shards) {
					const std::scoped_lock lock(shard.lock);
					a_out.insert(a_out.end(), shard.fadeDirty.begin(), shard.fadeDirty.end());
					shard.fadeDirty.clear();
					if (a_all) {
						a_out.insert(a_out.end(), shard.dirty.begin(), shard.dirty.end());
						shard.dirty.clear();
					}
				}
			}

			/** @brief Drops the records older than a_kept that a_keep does not name. Returns how many went. */
			template <class Keep>
			std::size_t Prune(std::uint64_t a_kept, const Keep& a_keep)
			{
				std::size_t dropped = 0;
				for (auto& shard : shards) {
					const std::scoped_lock lock(shard.lock);
					for (auto it = shard.map.begin(); it != shard.map.end();)
						if (it->second.kept < a_kept && !a_keep.contains(it->first)) {
							it = shard.map.erase(it);
							++dropped;
						} else
							++it;
				}
				return dropped;
			}

			std::size_t Size()
			{
				std::size_t size = 0;
				for (auto& shard : shards) {
					const std::scoped_lock lock(shard.lock);
					size += shard.map.size();
				}
				return size;
			}

		private:
			struct Shard
			{
				std::shared_mutex lock;  // the seal's parallel compose reads shared
				ankerl::unordered_dense::map<const void*, Record> map;
				std::vector<const void*> dirty, fadeDirty;
			};
			Shard& ShardOf(const void* a_key) { return shards[(reinterpret_cast<std::uintptr_t>(a_key) >> 5) % shards.size()]; }
			std::array<Shard, 32> shards;
		};

		Records<NodeValues>& Nodes()
		{
			static auto* records = new Records<NodeValues>();
			return *records;
		}
		Records<PropertyValues>& Properties()
		{
			static auto* records = new Records<PropertyValues>();
			return *records;
		}
		Records<AlphaValues>& Alphas()
		{
			static auto* records = new Records<AlphaValues>();
			return *records;
		}
		Records<GeometryValues>& Geometries()
		{
			static auto* records = new Records<GeometryValues>();
			return *records;
		}

		// ---- The structure: per watched geometry, computed on the thread that edited it ----

		constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;

		/** @brief A watched geometry's place in the scene: what its forward sort needs. */
		struct Structure
		{
			RE::NiPointer<RE::BSGeometry> geometry;  // held: an edit's walk reads it
			const void* ordered = nullptr;           // the nearest BSOrderedNode above it
			std::uint32_t orderedIndex = kNotFound;  // its ordinal under `ordered`
			// The BSFadeNodes on its chain with its ordinal under each: its property's fade node sorts it when no ordered node does.
			std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;
			std::vector<const void*> chain;  // its parents, nearest first
			bool mainOwned = false;          // its reference is the player or a projectile (written on the main thread)
			std::uint64_t kept = 0;
		};
		// Structures, and the indexes an edit finds the geometries it changes through. Edits take it unique; the seal shared.
		std::shared_mutex g_structureLock;
		ankerl::unordered_dense::map<const void*, Structure> g_structures;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_under;   // node -> watched geometries with it on their chain
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_sorted;  // ordered or fade node -> geometries with an ordinal under it
		std::vector<const void*> g_structureDirty;

		void Unlink(ankerl::unordered_dense::map<const void*, std::vector<const void*>>& a_index, const void* a_node, const void* a_geometry)
		{
			if (const auto it = a_index.find(a_node); it != a_index.end()) {
				std::erase(it->second, a_geometry);
				if (it->second.empty())
					a_index.erase(it);
			}
		}

		void UnlinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			for (const void* node : a_structure.chain)
				Unlink(g_under, node, a_geometry);
			if (a_structure.ordered)
				Unlink(g_sorted, a_structure.ordered, a_geometry);
			for (const auto& [node, index] : a_structure.fadeNodes)
				Unlink(g_sorted, node, a_geometry);
		}

		void LinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			for (const void* node : a_structure.chain)
				g_under[node].push_back(a_geometry);
			if (a_structure.ordered)
				g_sorted[a_structure.ordered].push_back(a_geometry);
			for (const auto& [node, index] : a_structure.fadeNodes)
				if (node != a_structure.ordered)
					g_sorted[node].push_back(a_geometry);
		}

		// ---- The bound keys: the watched nodes each writer's publish key moves ----

		struct BoundNode
		{
			RE::NiPointer<RE::NiAVObject> node;  // held: a publish reads its bound
			std::vector<const void*> keys;
			std::uint64_t kept = 0;
		};
		std::shared_mutex g_boundLock;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_boundKeys;  // a writer's key -> the watched nodes it moves
		ankerl::unordered_dense::map<const void*, BoundNode> g_boundNodes;

		struct Counters
		{
			std::atomic<std::uint64_t> keptSets{ 0 }, entries{ 0 }, duplicates{ 0 }, keptNs{ 0 }, keptMaxNs{ 0 }, seeded{ 0 };
			std::atomic<std::uint64_t> seals{ 0 }, sealNs{ 0 }, sealMaxNs{ 0 }, sealComposed{ 0 }, installs{ 0 }, installNs{ 0 }, installMaxNs{ 0 }, installComposed{ 0 }, sealLightsNs{ 0 }, sealDirtyNs{ 0 };
			std::atomic<std::uint64_t> tablesMade{ 0 }, changed{ 0 }, missing{ 0 }, pruned{ 0 };
			std::atomic<std::uint64_t> mainEntries{ 0 }, takes{ 0 }, takeNs{ 0 }, takeComposed{ 0 }, mainTables{ 0 }, mainChanged{ 0 };
			std::atomic<std::uint64_t> fadeNotes{ 0 }, fadeNotesOff{ 0 }, updates{ 0 }, boundPublishes{ 0 }, boundsRead{ 0 };
			std::atomic<std::uint64_t> edits{ 0 }, editWalks{ 0 }, editOrdinals{ 0 }, editNs{ 0 }, editMaxNs{ 0 }, watchedLate{ 0 };
			std::atomic<std::uint64_t> readRecord{ 0 }, readLive{ 0 };
			// Observe, by site and pass kind (lane pass, main-only pass).
			std::array<std::array<std::atomic<std::uint64_t>, 2>, 2> checked{}, noRecord{}, mismatched{};
		} g_stats;

		// ---- Engine reads: on the writer's thread at an event, or in the sampling job's seed. Never at the seal ----

		NodeValues ReadNode(const RE::NiAVObject& a_node)
		{
			NodeValues values;
			const auto& bound = a_node.worldBound;
			values.bound[0] = bound.center.x;
			values.bound[1] = bound.center.y;
			values.bound[2] = bound.center.z;
			values.bound[3] = bound.radius;
			if (const_cast<RE::NiAVObject&>(a_node).AsFadeNode()) {
				const auto* bytes = reinterpret_cast<const std::byte*>(&a_node);
				values.currentFade = *reinterpret_cast<const float*>(bytes + 0x130);
				values.lodType = *reinterpret_cast<const std::uint8_t*>(bytes + 0x153);
			}
			values.ignoreFade = a_node.GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade);
			return values;
		}

		PropertyValues ReadProperty(const RE::BSShaderProperty& a_property)
		{
			PropertyValues values;
			values.flags = a_property.flags.underlying();
			values.fadeNode = a_property.fadeNode;
			if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
				values.lighting = true;
				if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material))
					values.materialAlpha = material->materialAlpha;
			}
			return values;
		}

		/**
		* @brief The keys a writer publishes a_node's moves under: the node, every reference on its chain, or every node above it when there is
		* none, and its nearest ordered node. Mirrors FrameValues' KeysOf, the move keys WriterPublish's index uses.
		*/
		void KeysOf(const RE::NiAVObject& a_node, std::vector<const void*>& a_out)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			a_out.clear();
			a_out.push_back(&a_node);
			bool reference = false;
			for (const RE::NiAVObject* at = &a_node; at; at = at->parent)
				if (const void* owner = at->GetUserData()) {
					a_out.push_back(owner);
					reference = true;
				}
			if (!reference)
				for (const RE::NiAVObject* at = a_node.parent; at; at = at->parent)
					a_out.push_back(at);
			for (const RE::NiAVObject* at = a_node.parent; at; at = at->parent)
				if (at->GetRTTI() == orderedRtti.get()) {
					a_out.push_back(at);
					break;
				}
			std::sort(a_out.begin(), a_out.end());
			a_out.erase(std::unique(a_out.begin(), a_out.end()), a_out.end());
		}

		/**
		* @brief Watches a_node from now: its record, read now on this thread, and the keys its writers publish under. Call where the node is
		* alive: in the sampling job's member, or on the thread of an event that names it.
		*/
		void WatchNode(const RE::NiAVObject* a_node, std::uint64_t a_kept)
		{
			if (!a_node)
				return;
			auto& nodes = Nodes();
			const bool added = nodes.Watch(a_node, a_kept);
			{
				std::shared_lock lock(g_boundLock);
				if (const auto it = g_boundNodes.find(a_node); it != g_boundNodes.end() && it->second.kept >= a_kept && !added)
					return;
			}
			const auto seq = NextSeq();
			auto values = ReadNode(*a_node);
			values.boundSource = 1;
			values.boundThread = static_cast<std::uint32_t>(::GetCurrentThreadId());
			nodes.Write(a_node, seq, [&](NodeValues& a_values) {
				a_values = values;
				return true;
			});
			std::vector<const void*> keys;
			KeysOf(*a_node, keys);
			const std::unique_lock lock(g_boundLock);
			auto [it, fresh] = g_boundNodes.try_emplace(a_node);
			it->second.kept = (std::max)(it->second.kept, a_kept);
			if (!fresh)
				return;
			it->second.node.reset(const_cast<RE::NiAVObject*>(a_node));
			it->second.keys = std::move(keys);
			for (const void* key : it->second.keys)
				g_boundKeys[key].push_back(a_node);
		}

		/** @brief A watched node's keys made again after an attach moved it, and its bound read now. Any thread. */
		void RekeyNode(const RE::NiAVObject* a_node)
		{
			{
				std::shared_lock lock(g_boundLock);
				if (!g_boundNodes.contains(a_node))
					return;
			}
			std::vector<const void*> keys;
			KeysOf(*a_node, keys);
			{
				const std::unique_lock lock(g_boundLock);
				const auto it = g_boundNodes.find(a_node);
				if (it == g_boundNodes.end())
					return;
				if (it->second.keys != keys) {
					for (const void* key : it->second.keys)
						Unlink(g_boundKeys, key, a_node);
					it->second.keys = std::move(keys);
					for (const void* key : it->second.keys)
						g_boundKeys[key].push_back(a_node);
				}
			}
			Nodes().Refresh(a_node, [&](NodeValues& a_values) {
				const auto& bound = a_node->worldBound;
				const float values[4]{ bound.center.x, bound.center.y, bound.center.z, bound.radius };
				if (std::memcmp(a_values.bound, values, sizeof(values)) == 0)
					return false;
				std::memcpy(a_values.bound, values, sizeof(values));
				return true;
			});
		}

		/** @brief Watches a_property and its fade node, read now. */
		void WatchProperty(const RE::BSShaderProperty* a_property, std::uint64_t a_kept)
		{
			if (!a_property)
				return;
			auto& properties = Properties();
			properties.Watch(a_property, a_kept);
			const auto seq = NextSeq();
			const auto values = ReadProperty(*a_property);
			properties.Write(a_property, seq, [&](PropertyValues& a_values) {
				a_values = values;
				return true;
			});
			WatchNode(a_property->fadeNode, a_kept);
		}

		void WatchAlpha(const RE::NiAlphaProperty* a_alpha, std::uint64_t a_kept)
		{
			if (!a_alpha)
				return;
			auto& alphas = Alphas();
			alphas.Watch(a_alpha, a_kept);
			const auto seq = NextSeq();
			const std::uint16_t flags = a_alpha->alphaFlags;
			alphas.Write(a_alpha, seq, [&](AlphaValues& a_values) {
				a_values.flags = flags;
				return true;
			});
		}

		/** @brief a_geometry's chain: its parents, its nearest ordered node, the fade nodes on it, and whether the main thread writes it. */
		void WalkChain(const RE::BSGeometry& a_geometry, Structure& a_out, const void* a_detaching = nullptr)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			a_out.chain.clear();
			a_out.fadeNodes.clear();
			a_out.ordered = nullptr;
			a_out.orderedIndex = kNotFound;
			a_out.mainOwned = false;
			bool owned = false;
			// A detaching node ends the chain: what is above it is no longer the geometry's.
			if (&a_geometry == a_detaching)
				return;
			for (RE::NiAVObject* node = a_geometry.parent; node && a_out.chain.size() < Engine::kMaxParentDepth; node = node == a_detaching ? nullptr : node->parent) {
				a_out.chain.push_back(node);
				if (!a_out.ordered && node->GetRTTI() == orderedRtti.get())
					a_out.ordered = node;
				if (node->AsFadeNode())
					a_out.fadeNodes.emplace_back(node, kNotFound);
				if (const auto* owner = node->GetUserData(); owner && !owned) {
					owned = true;
					const auto type = owner->GetFormType();
					a_out.mainOwned = owner == player || (type >= RE::FormType::ProjectileMissile && type <= RE::FormType::ProjectileBarrier);
				}
			}
		}

		/**
		* @brief Every geometry's depth-first ordinal under a_node (null slots skipped), a_skip's subtree left out. Mirrors FrameValues'
		* OrdinalUnder, which counts the geometries before one.
		*/
		void OrdinalsUnder(const RE::NiNode& a_node, const void* a_skip, ankerl::unordered_dense::map<const void*, std::uint32_t>& a_out)
		{
			a_out.clear();
			std::uint32_t next = 0;
			std::vector<std::pair<const RE::NiNode*, std::size_t>> stack{ { &a_node, 0 } };
			while (!stack.empty()) {
				auto& [node, at] = stack.back();
				const auto children = Engine::Children(*node);
				if (at >= children.size()) {
					stack.pop_back();
					continue;
				}
				auto* object = children[at++].get();
				if (!object || object == a_skip)
					continue;
				if (object->AsGeometry())
					a_out.emplace(object, next++);
				else if (const auto* child = object->AsNode(); child && stack.size() < Engine::kMaxParentDepth)
					stack.emplace_back(child, 0);
			}
		}

		using Ordinals = ankerl::unordered_dense::map<const void*, std::uint32_t>;

		/** @brief a_ordinals (OrdinalsUnder a_node) into the structures of the geometries sorted under a_node. g_structureLock held unique. */
		void ApplyOrdinals(const void* a_node, const Ordinals& a_ordinals)
		{
			const auto sorted = g_sorted.find(a_node);
			if (sorted == g_sorted.end())
				return;
			for (const void* geometry : sorted->second) {
				const auto it = g_structures.find(geometry);
				if (it == g_structures.end())
					continue;
				auto& structure = it->second;
				const auto at = a_ordinals.find(geometry);
				const std::uint32_t index = at != a_ordinals.end() ? at->second : kNotFound;
				if (structure.ordered == a_node)
					structure.orderedIndex = index;
				for (auto& [fade, fadeIndex] : structure.fadeNodes)
					if (fade == a_node)
						fadeIndex = index;
				g_structureDirty.push_back(geometry);
			}
		}

		/** @brief Walks made outside the lock, then linked in: the seal's compose waits only for the link. */
		struct Walked
		{
			const void* geometry = nullptr;
			Structure structure;
		};

		/** @brief Links a_walked and applies the ordinals under a_sortNodes (computed outside the lock). Returns the sort nodes' count. */
		void LinkWalked(std::vector<Walked>& a_walked, const std::vector<std::pair<const void*, Ordinals>>& a_ordinals, std::uint64_t a_kept, bool a_replace)
		{
			const std::unique_lock lock(g_structureLock);
			for (auto& walked : a_walked) {
				// A carried geometry whose structure a prune took meanwhile has no walk here: the next set seeds it.
				if (!walked.structure.geometry && !g_structures.contains(walked.geometry))
					continue;
				auto [it, added] = g_structures.try_emplace(walked.geometry);
				if (!added) {
					it->second.kept = (std::max)(it->second.kept, a_kept);
					if (!a_replace)
						continue;
					UnlinkStructure(walked.geometry, it->second);
					walked.structure.kept = it->second.kept;
				} else
					walked.structure.kept = a_kept;
				it->second = std::move(walked.structure);
				LinkStructure(walked.geometry, it->second);
				g_structureDirty.push_back(walked.geometry);
			}
			for (const auto& [node, ordinals] : a_ordinals)
				ApplyOrdinals(node, ordinals);
		}

		// ---- Composing an entry's other half from the records (main thread, no engine reads) ----

		/** @brief The keys an entry's other half reads, by role. */
		struct EntryKeys
		{
			enum Role : std::size_t
			{
				kGeometry,
				kRoot,
				kProperty,
				kAlpha,
				kLayer,
				kFade,
				kLayerFade,
				kSort,
				kRoles
			};
			std::array<const void*, kRoles> keys{};
			bool operator==(const EntryKeys&) const = default;
		};

		/** @brief The fade node row of a property's record (LodFadeNodeOf). False when its fade node has no record. */
		bool FadeRow(const PropertyValues* a_property, float (&a_out)[4])
		{
			if (!a_property || !a_property->fadeNode) {
				a_out[0] = a_out[1] = a_out[2] = 0.0f;
				a_out[3] = -1.0f;
				return true;
			}
			NodeValues fade;
			if (!Nodes().Get(a_property->fadeNode, fade))
				return false;
			const auto row = LodFadeNodeRow(a_property->flags, fade.bound, fade.lodType, fade.ignoreFade);
			std::memcpy(a_out, row.data(), sizeof(a_out));
			return true;
		}

		/**
		* @brief An entry's other half from the records: false when one it needs is missing. a_structure is the geometry's (copied under the
		* structure lock). Mirrors FrameValues' StoreListedRoot, StoreFadeNode and StoreForwardSort.
		*/
		bool Compose(const Entry& a_entry, const Structure* a_structure, OtherHalf& a_out, EntryKeys& a_keys)
		{
			a_keys = {};
			a_keys.keys[EntryKeys::kGeometry] = a_entry.geometry.get();
			a_keys.keys[EntryKeys::kRoot] = a_entry.listedRoot.get();
			std::memset(&a_out, 0, sizeof(a_out));
			GeometryValues geometry;
			if (!a_structure || !Geometries().Get(a_entry.geometry.get(), geometry))
				return false;
			a_keys.keys[EntryKeys::kProperty] = geometry.property;
			a_keys.keys[EntryKeys::kAlpha] = geometry.alpha;
			// The sun entry: the listed root's bound, or an unbounded sphere.
			NodeValues root;
			if (a_entry.listedRoot) {
				if (!Nodes().Get(a_entry.listedRoot.get(), root))
					return false;
			}
			if (a_entry.listedRoot && root.bound[3] >= 0.0f)
				std::memcpy(a_out.half, root.bound, sizeof(root.bound));
			else
				a_out.half[3] = std::numeric_limits<float>::max();
			// The fade node.
			PropertyValues property;
			const bool hasProperty = geometry.property && Properties().Get(geometry.property, property);
			if (geometry.property && !hasProperty)
				return false;
			a_keys.keys[EntryKeys::kFade] = hasProperty ? property.fadeNode : nullptr;
			float fadeRow[4];
			if (!FadeRow(hasProperty ? &property : nullptr, fadeRow))
				return false;
			std::memcpy(a_out.half + 4, fadeRow, sizeof(fadeRow));
			// The forward sort: a blended or fading part sorts at its ordered node's centre, or with its root's parts at the fade node's
			// centre, last child first.
			bool blended = false;
			if (geometry.alpha) {
				AlphaValues alpha;
				if (!Alphas().Get(geometry.alpha, alpha))
					return false;
				blended = (alpha.flags & 1) != 0;
			}
			if (!blended && hasProperty && property.lighting)
				blended = property.materialAlpha < 1.0f;
			const void* fadeNode = hasProperty ? property.fadeNode : nullptr;
			std::uint32_t fadeIndex = kNotFound;
			bool fadeOnChain = false;
			for (const auto& [node, index] : a_structure->fadeNodes)
				if (node == fadeNode) {
					fadeOnChain = true;
					fadeIndex = index;
				}
			bool fading = false;
			if (fadeOnChain) {
				NodeValues fade;
				if (!Nodes().Get(fadeNode, fade))
					return false;
				fading = fade.currentFade < 1.0f;
			}
			if (blended || fading) {
				const void* sort = a_structure->ordered ? a_structure->ordered : fading ? fadeNode : nullptr;
				const std::uint32_t index = a_structure->ordered ? a_structure->orderedIndex : fadeIndex;
				a_keys.keys[EntryKeys::kSort] = sort;
				if (sort && index != kNotFound) {
					NodeValues node;
					if (!Nodes().Get(sort, node))
						return false;
					std::uint32_t key = index;
					if (sort == fadeNode && !a_structure->ordered)
						key = 0xFFFFu - (std::min)(key, 0xFFFEu);
					a_out.half[8] = node.bound[0];
					a_out.half[9] = node.bound[1];
					a_out.half[10] = node.bound[2];
					a_out.half[11] = std::bit_cast<float>(key + 1);
				}
			} else
				a_keys.keys[EntryKeys::kSort] = a_structure->ordered;
			// The layer's fade node.
			if (a_entry.layer && geometry.layer) {
				a_keys.keys[EntryKeys::kLayer] = geometry.layer;
				PropertyValues layer;
				if (!Properties().Get(geometry.layer, layer))
					return false;
				a_keys.keys[EntryKeys::kLayerFade] = layer.fadeNode;
				if (!FadeRow(&layer, a_out.layerFade))
					return false;
			} else if (a_entry.layer) {
				a_out.layerFade[3] = -1.0f;
			}
			return true;
		}

		// ---- The main thread's state: the kept set it composes, its values and the index from record keys to entries ----

		struct State
		{
			std::shared_ptr<const Kept> kept;
			std::vector<OtherHalf> values;  // by entry, as composed last
			std::vector<std::uint8_t> valid;
			// Kept across sets, updated by what a set adds and drops: each entry's record keys, and a record's key -> the entries that read it.
			ankerl::unordered_dense::map<EntryKey, EntryKeys, EntryKeyHash> keys;
			ankerl::unordered_dense::map<const void*, std::vector<EntryKey>> index;
			std::vector<std::uint32_t> mainEntries;
			std::shared_ptr<const SceneTable::MainValues> overlay;  // entries composed at takes that differ from the sealed values
		};
		State& MainState()
		{
			static auto* state = new State();
			return *state;
		}
		// Main thread: the last table made. Never destroyed: nothing may release engine objects at the process's end.
		std::shared_ptr<const SceneTable>& Current()
		{
			static auto* table = new std::shared_ptr<const SceneTable>();
			return *table;
		}
		std::uint64_t g_version = 0;
		// The newest kept set the sampling job handed over. Never destroyed, as above.
		std::atomic<std::shared_ptr<const Kept>>& KeptSlot()
		{
			static auto* slot = new std::atomic<std::shared_ptr<const Kept>>();
			return *slot;
		}
		// The sampling job's last kept set: SeedKept seeds what it did not hold.
		std::shared_ptr<const Kept>& SeededSet()
		{
			static auto* kept = new std::shared_ptr<const Kept>();
			return *kept;
		}

		void IndexEntry(State& a_state, const EntryKey& a_entry, const EntryKeys& a_keys, int a_delta)
		{
			for (std::size_t r = 0; r < a_keys.keys.size(); ++r) {
				const void* key = a_keys.keys[r];
				if (!key || std::find(a_keys.keys.begin(), a_keys.keys.begin() + r, key) != a_keys.keys.begin() + r)
					continue;
				if (a_delta > 0)
					a_state.index[key].push_back(a_entry);
				else if (const auto it = a_state.index.find(key); it != a_state.index.end()) {
					std::erase(it->second, a_entry);
					if (it->second.empty())
						a_state.index.erase(it);
				}
			}
		}

		/** @brief a_keys as the entry's record keys, the index following. */
		void SetKeys(State& a_state, const EntryKey& a_entry, const EntryKeys& a_keys)
		{
			auto [it, added] = a_state.keys.try_emplace(a_entry, a_keys);
			if (!added) {
				if (it->second == a_keys)
					return;
				IndexEntry(a_state, a_entry, it->second, -1);
				it->second = a_keys;
			}
			IndexEntry(a_state, a_entry, a_keys, 1);
		}

		/** @brief One entry composed again, before it is applied to the state. */
		struct Composed
		{
			OtherHalf value;
			EntryKeys keys;
			bool valid = false;
		};

		/** @brief Entry a_entry composed from the records. g_structureLock held shared. */
		void ComposeEntry(const State& a_state, std::uint32_t a_entry, Composed& a_out)
		{
			const auto& entry = a_state.kept->entries[a_entry];
			if (!entry.geometry) {
				a_out = {};
				return;
			}
			const auto it = g_structures.find(entry.geometry.get());
			a_out.valid = Compose(entry, it != g_structures.end() ? &it->second : nullptr, a_out.value, a_out.keys);
		}

		/** @brief a_composed into the state. True when the entry's value or validity changed. */
		bool Apply(State& a_state, std::uint32_t a_entry, const Composed& a_composed)
		{
			const auto& entry = a_state.kept->entries[a_entry];
			SetKeys(a_state, EntryKey{ entry.geometry.get(), entry.listedRoot.get() }, a_composed.keys);
			const bool changed = (a_state.valid[a_entry] != 0) != a_composed.valid ||
			                     (a_composed.valid && std::memcmp(&a_state.values[a_entry], &a_composed.value, sizeof(OtherHalf)) != 0);
			if (!a_composed.valid && a_state.kept->entries[a_entry].geometry)
				g_stats.missing.fetch_add(1, std::memory_order_relaxed);
			a_state.valid[a_entry] = a_composed.valid ? 1 : 0;
			a_state.values[a_entry] = a_composed.value;
			return changed;
		}

		void AddKeys(const Entry& a_entry, std::vector<const void*>& a_changed)
		{
			a_changed.push_back(a_entry.geometry.get());
			if (a_entry.listedRoot)
				a_changed.push_back(a_entry.listedRoot.get());
		}

		/** @brief The entries of a_state's set that read the keys. */
		void EntriesOf(const State& a_state, const std::vector<const void*>& a_keys, std::vector<std::uint32_t>& a_out)
		{
			for (const void* key : a_keys)
				if (const auto it = a_state.index.find(key); it != a_state.index.end())
					for (const auto& entry : it->second)
						if (const auto at = a_state.kept->at.find(entry); at != a_state.kept->at.end())
							a_out.push_back(at->second);
		}

		/**
		* @brief A new kept set. Entries the last set held keep their values unless a_dirty names one of their records; the rest are composed
		* (in parallel). The index follows what the set adds and drops, and the records nothing watches any more go every few sets. Main
		* thread. The keys whose value differs from the last table go to a_changed.
		*/
		void Install(State& a_state, std::shared_ptr<const Kept> a_kept, const SceneTable* a_previous, const std::vector<const void*>& a_dirty,
			std::vector<const void*>& a_changed)
		{
			const auto start = NowNs();
			const std::size_t count = a_kept->entries.size();
			// The last set's entries whose records changed since the last seal.
			ankerl::unordered_dense::set<EntryKey, EntryKeyHash> dirty;
			if (a_state.kept) {
				std::vector<std::uint32_t> touched;
				EntriesOf(a_state, a_dirty, touched);
				for (const auto i : touched) {
					const auto& entry = a_state.kept->entries[i];
					dirty.insert(EntryKey{ entry.geometry.get(), entry.listedRoot.get() });
				}
			}
			State next;
			next.kept = std::move(a_kept);
			next.keys = std::move(a_state.keys);
			next.index = std::move(a_state.index);
			next.values.resize(count);
			next.valid.assign(count, 0);
			std::vector<std::uint32_t> compose;
			for (std::size_t i = 0; i < count; ++i) {
				const auto& entry = next.kept->entries[i];
				if (!entry.geometry)
					continue;
				const EntryKey key{ entry.geometry.get(), entry.listedRoot.get() };
				if (a_state.kept && !dirty.contains(key))
					if (const auto old = a_state.kept->at.find(key); old != a_state.kept->at.end()) {
						next.values[i] = a_state.values[old->second];
						next.valid[i] = a_state.valid[old->second];
						continue;
					}
				compose.push_back(static_cast<std::uint32_t>(i));
			}
			// The last set's entries this one drops leave the index.
			if (a_state.kept)
				for (const auto& entry : a_state.kept->entries) {
					const EntryKey key{ entry.geometry.get(), entry.listedRoot.get() };
					if (next.kept->at.contains(key))
						continue;
					if (const auto it = next.keys.find(key); it != next.keys.end()) {
						IndexEntry(next, key, it->second, -1);
						next.keys.erase(it);
					}
				}
			std::vector<Composed> composed(compose.size());
			{
				const std::shared_lock lock(g_structureLock);
				const auto run = [&](std::size_t a_begin, std::size_t a_end) {
					for (std::size_t c = a_begin; c < a_end; ++c)
						ComposeEntry(next, compose[c], composed[c]);
				};
				if (compose.size() > 64)
					RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", compose.size(), 32, run);
				else
					run(0, compose.size());
				for (std::size_t i = 0; i < count; ++i)
					if (const auto& entry = next.kept->entries[i]; entry.geometry)
						if (const auto it = g_structures.find(entry.geometry.get()); it != g_structures.end() && it->second.mainOwned)
							next.mainEntries.push_back(static_cast<std::uint32_t>(i));
			}
			for (std::size_t c = 0; c < compose.size(); ++c) {
				const auto i = compose[c];
				Apply(next, i, composed[c]);
				const auto& entry = next.kept->entries[i];
				const OtherHalf* old = a_previous ? a_previous->Find(entry.geometry.get(), entry.listedRoot.get()) : nullptr;
				if (!next.valid[i] || !old || std::memcmp(old, &next.values[i], sizeof(OtherHalf)) != 0)
					AddKeys(entry, a_changed);
			}
			g_stats.installComposed.fetch_add(compose.size(), std::memory_order_relaxed);
			// The records no entry of this set reads and no newer set watches go, every few sets: a set mostly carries the last one's.
			const auto version = next.kept->version;
			static std::uint64_t installs = 0;
			std::size_t dropped = 0;
			if (++installs % 8 == 0) {
				dropped += Nodes().Prune(version, next.index) + Properties().Prune(version, next.index) + Alphas().Prune(version, next.index) +
				           Geometries().Prune(version, next.index);
				{
					const std::unique_lock lock(g_structureLock);
					for (auto it = g_structures.begin(); it != g_structures.end();)
						if (it->second.kept < version && !next.index.contains(it->first)) {
							UnlinkStructure(it->first, it->second);
							EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(it->second.geometry)));
							it = g_structures.erase(it);
							++dropped;
						} else
							++it;
				}
				const std::unique_lock lock(g_boundLock);
				for (auto it = g_boundNodes.begin(); it != g_boundNodes.end();)
					if (it->second.kept < version && !next.index.contains(it->first)) {
						for (const void* key : it->second.keys)
							Unlink(g_boundKeys, key, it->first);
						EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(it->second.node)));
						it = g_boundNodes.erase(it);
						++dropped;
					} else
						++it;
			}
			g_stats.pruned.fetch_add(dropped, std::memory_order_relaxed);
			g_stats.mainEntries.store(next.mainEntries.size(), std::memory_order_relaxed);
			a_state = std::move(next);
			const auto ns = NowNs() - start;
			g_stats.installs.fetch_add(1, std::memory_order_relaxed);
			g_stats.installNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.installMaxNs, ns);
		}

		/** @brief The entries the keys name, composed again (in parallel when many). Returns how many; their move keys go to a_changed when their value changed. */
		std::size_t ComposeKeys(State& a_state, const std::vector<const void*>& a_keys, const std::vector<std::uint32_t>* a_also, std::vector<std::uint32_t>& a_composed,
			std::vector<const void*>& a_changed)
		{
			a_composed.clear();
			EntriesOf(a_state, a_keys, a_composed);
			if (a_also)
				a_composed.insert(a_composed.end(), a_also->begin(), a_also->end());
			std::ranges::sort(a_composed);
			a_composed.erase(std::ranges::unique(a_composed).begin(), a_composed.end());
			// Main thread only; the parallel workers write their own slots of it.
			static std::vector<Composed> composedOut;
			auto& t_out = composedOut;
			t_out.resize(a_composed.size());
			{
				const std::shared_lock lock(g_structureLock);
				const auto compose = [&](std::size_t a_begin, std::size_t a_end) {
					for (std::size_t i = a_begin; i < a_end; ++i)
						ComposeEntry(a_state, a_composed[i], t_out[i]);
				};
				if (a_composed.size() > 64)
					RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", a_composed.size(), 32, compose);
				else
					compose(0, a_composed.size());
			}
			for (std::size_t i = 0; i < a_composed.size(); ++i)
				if (Apply(a_state, a_composed[i], t_out[i]))
					AddKeys(a_state.kept->entries[a_composed[i]], a_changed);
			return a_composed.size();
		}

		/** @brief The shadow scene node's active and shadow lights, now. Main thread, at the seal. */
		struct LightStats
		{
			std::atomic<std::uint64_t> sealed{ 0 };
			std::atomic<std::uint64_t> readRecord{ 0 }, readMain{ 0 }, readNoRecord{ 0 };
		} g_lights;

		LightRecord RecordOf(const RE::BSLight& a_light, const RE::NiLight& a_niLight)
		{
			LightRecord record{};
			const auto& data = const_cast<RE::NiLight&>(a_niLight).GetLightRuntimeData();
			record.position[0] = a_niLight.world.translate.x;
			record.position[1] = a_niLight.world.translate.y;
			record.position[2] = a_niLight.world.translate.z;
			record.radius = data.radius.x;
			record.fade = data.fade;
			record.diffuse[0] = data.diffuse.red;
			record.diffuse[1] = data.diffuse.green;
			record.diffuse[2] = data.diffuse.blue;
			record.lodDimmer = a_light.lodDimmer;
			record.hidden = a_niLight.GetFlags().any(RE::NiAVObject::Flag::kHidden);
			return record;
		}

		std::shared_ptr<const SceneTable::Lights> SealLights()
		{
			auto lights = std::make_shared<SceneTable::Lights>();
			auto* state = globals::game::smState;
			auto* node = state ? state->shadowSceneNode[0] : nullptr;
			if (!node)
				return lights;
			auto& data = node->GetRuntimeData();
			const auto add = [&](const RE::BSLight* a_light) {
				const auto* niLight = a_light ? a_light->light.get() : nullptr;
				if (niLight)
					lights->insert_or_assign(a_light, RecordOf(*a_light, *niLight));
			};
			for (const auto& light : data.activeLights)
				add(light.get());
			for (const auto& light : data.activeShadowLights)
				add(light.get());
			g_lights.sealed.store(lights->size(), std::memory_order_relaxed);
			return lights;
		}

		bool SameLights(const SceneTable::Lights* a_a, const SceneTable::Lights* a_b)
		{
			if (!a_a || !a_b || a_a->size() != a_b->size())
				return false;
			for (const auto& [light, record] : *a_a) {
				const auto it = a_b->find(light);
				if (it == a_b->end() || std::memcmp(&it->second, &record, sizeof(record)) != 0)
					return false;
			}
			return true;
		}

		/** @brief Whether a_object's nearest reference is the player or a projectile, which the main thread writes between seals. */
		bool MainOwned(const RE::NiAVObject* a_object)
		{
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (const auto* owner = a_object->GetUserData()) {
					const auto type = owner->GetFormType();
					return owner == player || (type >= RE::FormType::ProjectileMissile && type <= RE::FormType::ProjectileBarrier);
				}
			return false;
		}

		/** @brief Every record's dirty key since the last seal (a_seal), or only the fade nodes' (a take). */
		std::vector<const void*> TakeDirty(bool a_seal)
		{
			std::vector<const void*> keys;
			Nodes().TakeDirty(keys, a_seal);
			if (a_seal) {
				Properties().TakeDirty(keys, true);
				Alphas().TakeDirty(keys, true);
				Geometries().TakeDirty(keys, true);
				const std::unique_lock lock(g_structureLock);
				keys.insert(keys.end(), g_structureDirty.begin(), g_structureDirty.end());
				g_structureDirty.clear();
			}
			std::ranges::sort(keys);
			keys.erase(std::ranges::unique(keys).begin(), keys.end());
			return keys;
		}

		std::atomic<std::uint64_t> g_boundChecks{ 0 }, g_boundStale{ 0 };
		std::array<std::atomic<std::uint64_t>, 4> g_boundStaleBySource{};
		std::uint32_t g_boundExamples = 0;

		/**
		* @brief Observe only: every watched node's bound record against the live bound at the seal, by the record's last writer. Tells a
		* bound written after its last publish (a writer with no event) from one written after the seal.
		*/
		void ObserveBounds()
		{
			const std::shared_lock lock(g_boundLock);
			for (const auto& [key, node] : g_boundNodes) {
				NodeValues record;
				if (!node.node || !Nodes().Get(key, record))
					continue;
				g_boundChecks.fetch_add(1, std::memory_order_relaxed);
				const auto& bound = node.node->worldBound;
				const float live[4]{ bound.center.x, bound.center.y, bound.center.z, bound.radius };
				if (std::memcmp(live, record.bound, sizeof(live)) == 0)
					continue;
				g_boundStale.fetch_add(1, std::memory_order_relaxed);
				g_boundStaleBySource[record.boundSource & 3].fetch_add(1, std::memory_order_relaxed);
				if (g_boundExamples < 20) {
					++g_boundExamples;
					const auto* object = node.node.get();
					const RE::TESObjectREFR* owner = nullptr;
					for (const RE::NiAVObject* at = object; at && !owner; at = at->parent)
						owner = at->GetUserData();
					logger::info("[SimPub] scene observe: bound of '{}' ({:08X}) stale at the seal: live ({:.3f} {:.3f} {:.3f} {:.3f}), record ({:.3f} {:.3f} {:.3f} {:.3f}) written by {} on thread {}",
						object->name.c_str() ? object->name.c_str() : "", owner ? owner->GetFormID() : 0, live[0], live[1], live[2], live[3], record.bound[0], record.bound[1],
						record.bound[2], record.bound[3], record.boundSource, record.boundThread);
				}
			}
		}

		/** @brief At a seal: the entries whose records changed composed again (a new kept set: every entry). Main thread, no engine reads. */
		std::shared_ptr<const void> Seal()
		{
			auto& current = Current();
			auto& state = MainState();
			const auto start = NowNs();
			auto lights = SealLights();
			if (Simulation::Publication::Observes(Family::Scene))
				ObserveBounds();
			const auto lit = NowNs();
			auto kept = KeptSlot().load(std::memory_order_acquire);
			auto dirty = TakeDirty(true);
			const auto drained = NowNs();
			g_stats.sealLightsNs.fetch_add(lit - start, std::memory_order_relaxed);
			g_stats.sealDirtyNs.fetch_add(drained - lit, std::memory_order_relaxed);
			auto changed = std::make_shared<std::vector<const void*>>();
			const auto* previous = current.get();
			if (kept && kept != state.kept)
				Install(state, std::move(kept), previous, dirty, *changed);
			else if (state.kept) {
				thread_local std::vector<std::uint32_t> composed;
				g_stats.sealComposed.fetch_add(ComposeKeys(state, dirty, nullptr, composed, *changed), std::memory_order_relaxed);
			}
			std::ranges::sort(*changed);
			changed->erase(std::ranges::unique(*changed).begin(), changed->end());
			const auto ns = NowNs() - start;
			g_stats.seals.fetch_add(1, std::memory_order_relaxed);
			g_stats.sealNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.sealMaxNs, ns);
			const bool sameSet = previous && previous->kept == state.kept;
			if (sameSet && changed->empty() && !previous->mainValues && SameLights(previous->lights.get(), lights.get()))
				return current;
			auto table = std::make_shared<SceneTable>();
			table->lights = std::move(lights);
			table->kept = state.kept;
			if (state.kept) {
				// Entries with no record are left out: their rows read live.
				auto values = std::make_shared<std::vector<OtherHalf>>(state.values);
				for (std::size_t i = 0; i < state.valid.size(); ++i)
					if (!state.valid[i])
						(*values)[i].half[3] = std::numeric_limits<float>::quiet_NaN();
				table->values = std::move(values);
			}
			state.overlay = nullptr;
			g_stats.changed.fetch_add(changed->size(), std::memory_order_relaxed);
			table->changed = std::move(changed);
			table->version = ++g_version;
			table->after = previous ? previous->version : 0;
			g_stats.tablesMade.fetch_add(1, std::memory_order_relaxed);
			current = std::move(table);
			return current;
		}

		/**
		* @brief At a take between seals: the player's and projectiles' entries (written on the main thread when decoupled) and the entries
		* under a fade node whose fade changed, composed again into the table's overlay. Main thread, no engine reads.
		*/
		std::shared_ptr<const void> TakeMain()
		{
			auto& current = Current();
			auto& state = MainState();
			const auto dirty = TakeDirty(false);
			if (!current || !current->values || current->kept != state.kept || !state.kept)
				return current;
			const auto start = NowNs();
			std::vector<const void*> changed;
			thread_local std::vector<std::uint32_t> composed;
			g_stats.takeComposed.fetch_add(ComposeKeys(state, dirty, &state.mainEntries, composed, changed), std::memory_order_relaxed);
			g_stats.takes.fetch_add(1, std::memory_order_relaxed);
			if (changed.empty()) {
				g_stats.takeNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
				return current;
			}
			auto overlay = state.overlay ? std::make_shared<SceneTable::MainValues>(*state.overlay) : std::make_shared<SceneTable::MainValues>();
			for (const auto i : composed) {
				OtherHalf value = state.values[i];
				if (!state.valid[i])
					value.half[3] = std::numeric_limits<float>::quiet_NaN();
				if (std::memcmp(&(*current->values)[i], &value, sizeof(value)) != 0)
					overlay->insert_or_assign(i, value);
				else
					overlay->erase(i);
			}
			std::ranges::sort(changed);
			changed.erase(std::ranges::unique(changed).begin(), changed.end());
			auto table = std::make_shared<SceneTable>(*current);
			if (overlay->empty())
				table->mainValues = nullptr;
			else
				table->mainValues = overlay;
			state.overlay = std::move(overlay);
			g_stats.mainChanged.fetch_add(changed.size(), std::memory_order_relaxed);
			table->changed = std::make_shared<const std::vector<const void*>>(std::move(changed));
			table->after = current->version;
			table->version = ++g_version;
			g_stats.mainTables.fetch_add(1, std::memory_order_relaxed);
			g_stats.takeNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
			current = std::move(table);
			return current;
		}

		/** @brief The family's table for a step (Publication::Hooks::take). */
		std::shared_ptr<const void> Take(bool a_seal, [[maybe_unused]] std::uint64_t a_step)
		{
			return a_seal ? Seal() : TakeMain();
		}

		// ---- Observe ----

		constexpr std::size_t kSun = 0, kFade = 4, kSort = 8;
		enum Field : std::size_t
		{
			kSunBound,    // the sun entry: the listed root's bound
			kFadeCentre,  // the fade node's centre
			kFadeBits,    // the fade node's LOD bits and hold (w)
			kSortCentre,  // the forward sort's node centre
			kSortKey,     // the forward sort's ordinal (w)
			kLayerFade,   // the layer property's fade node
			kFields
		};
		constexpr std::array<const char*, kFields> kFieldNames{ "sun-entry", "fade-centre", "fade-bits", "sort-centre", "sort-key", "layer-fade" };
		std::array<std::array<std::atomic<std::uint64_t>, 2>, kFields> g_fields{};
		std::mutex g_examplesLock;
		std::uint32_t g_examples = 0;
		constexpr std::uint32_t kMaxExamples = 40;

		bool Differs(const float* a_a, const float* a_b, std::size_t a_count)
		{
			return std::memcmp(a_a, a_b, a_count * sizeof(float)) != 0;
		}

		const char* NameOf(const RE::NiAVObject* a_object)
		{
			return a_object && a_object->name.c_str() ? a_object->name.c_str() : "";
		}

		/** @brief The reference above a_object, for the examples. */
		std::string OwnerOf(const RE::NiAVObject* a_object)
		{
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (auto* owner = a_object->GetUserData()) {
					const char* name = owner->GetName();
					return fmt::format("{:08X} {}", owner->GetFormID(), name ? name : "");
				}
			return "-";
		}

		enum LightField : std::size_t
		{
			kLightPosition,
			kLightRadius,
			kLightFade,
			kLightDiffuse,
			kLightDimmer,
			kLightHidden,
			kLightFields
		};
		constexpr std::array<const char*, kLightFields> kLightFieldNames{ "position", "radius", "fade", "diffuse", "lod-dimmer", "hidden" };
		enum LightOwner : std::size_t
		{
			kOwnerPlayer,
			kOwnerActor,
			kOwnerReference,
			kOwnerNone,
			kLightOwners
		};
		constexpr std::array<const char*, kLightOwners> kLightOwnerNames{ "player", "actor", "reference", "none" };
		struct LightObserve
		{
			std::array<std::atomic<std::uint64_t>, kLightOwners> checked{}, noRecord{}, mismatched{};
			std::array<std::atomic<std::uint64_t>, kLightFields> fields{};
		} g_lightObserve;
	}

	Kept::~Kept()
	{
		if (entries.empty())
			return;
		// The last step holding the set may go on any thread: the references go to the engine lane.
		EngineReleases::PushOwner(std::make_shared<std::vector<Entry>>(std::move(entries)));
	}

	const OtherHalf* SceneTable::Find(const void* a_geometry, const void* a_listedRoot) const
	{
		if (!kept || !values)
			return nullptr;
		const auto it = kept->at.find(EntryKey{ a_geometry, a_listedRoot });
		if (it == kept->at.end())
			return nullptr;
		const OtherHalf* value = &(*values)[it->second];
		if (mainValues)
			if (const auto main = mainValues->find(it->second); main != mainValues->end())
				value = &main->second;
		// An entry whose records were missing when it was composed has none.
		return std::isnan(value->half[3]) ? nullptr : value;
	}

	bool Publishing() noexcept
	{
		return Simulation::Publication::Publishes(Family::Scene) && !REL::Module::IsVR();
	}

	void InstallScene()
	{
		if (!Publishing())
			return;
		// The bounds come from the actor and object families' publishes.
		if (!Simulation::Publication::Publishes(Family::Actors) || !Simulation::Publication::Publishes(Family::Objects))
			::RenderGraph::Fatal("simulation snapshot", "the scene family needs the actor and object families (CS_SIM_SNAPSHOT_FAMILIES): their publishes carry the bounds it keeps");
		Simulation::Publication::RegisterFamily(Family::Scene, { .take = &Take, .beforeSeal = nullptr, .stats = &Stats });
		logger::info("[SimPub] scene: the placement rows' other half (sun entry, fade node, forward sort) of FrameValues' kept geometries, kept from DCLF's "
					 "scene events and the writers' publishes, composed at the seal");
	}

	void SeedKept(Kept& a_kept)
	{
		if (!Publishing())
			return;
		auto& seeded = SeededSet();
		const auto* previous = seeded.get();
		const auto version = a_kept.version;
		// The geometries new to the set, each once.
		std::vector<const RE::BSGeometry*> fresh;
		for (const auto& entry : a_kept.entries) {
			if (!entry.geometry)
				continue;
			if (previous && previous->at.contains(EntryKey{ entry.geometry.get(), entry.listedRoot.get() }))
				continue;
			++a_kept.seeded;
			WatchNode(entry.listedRoot.get(), version);
			fresh.push_back(entry.geometry.get());
		}
		std::ranges::sort(fresh);
		fresh.erase(std::ranges::unique(fresh).begin(), fresh.end());
		for (const auto* geometry : fresh) {
			const auto& data = geometry->GetGeometryRuntimeData();
			const auto* property = data.shaderProperty.get();
			const auto* alpha = data.alphaProperty.get();
			const auto* layer = LayerPropertyOf(*geometry);
			auto& geometries = Geometries();
			geometries.Watch(geometry, version);
			const auto seq = NextSeq();
			geometries.Write(geometry, seq, [&](GeometryValues& a_values) {
				a_values = { property, alpha, layer };
				return true;
			});
			WatchProperty(property, version);
			WatchProperty(layer, version);
			WatchAlpha(alpha, version);
		}
		// The structure: walks and ordinal passes here, then linked under the lock.
		std::vector<Walked> walked;
		{
			const std::shared_lock lock(g_structureLock);
			for (const auto* geometry : fresh)
				if (!g_structures.contains(geometry))
					walked.push_back({ geometry, {} });
		}
		std::vector<const void*> sortNodes;
		for (auto& [geometry, structure] : walked) {
			structure.geometry.reset(const_cast<RE::BSGeometry*>(static_cast<const RE::BSGeometry*>(geometry)));
			WalkChain(*structure.geometry, structure);
			if (structure.ordered) {
				sortNodes.push_back(structure.ordered);
				WatchNode(static_cast<const RE::NiAVObject*>(structure.ordered), version);
			}
			for (const auto& [node, index] : structure.fadeNodes)
				sortNodes.push_back(node);
		}
		std::ranges::sort(sortNodes);
		sortNodes.erase(std::ranges::unique(sortNodes).begin(), sortNodes.end());
		std::vector<std::pair<const void*, Ordinals>> ordinals(sortNodes.size());
		for (std::size_t i = 0; i < sortNodes.size(); ++i) {
			ordinals[i].first = sortNodes[i];
			OrdinalsUnder(*static_cast<const RE::NiNode*>(sortNodes[i]), nullptr, ordinals[i].second);
		}
		// Geometries carried from another set keep their structure; their records are stamped with this set.
		for (const auto* geometry : fresh)
			if (std::ranges::find(walked, static_cast<const void*>(geometry), &Walked::geometry) == walked.end())
				walked.push_back({ geometry, {} });
		LinkWalked(walked, ordinals, version, false);
	}

	void Keep(std::shared_ptr<const Kept> a_kept)
	{
		if (!a_kept)
			return;
		g_stats.keptSets.fetch_add(1, std::memory_order_relaxed);
		g_stats.entries.store(a_kept->entries.size(), std::memory_order_relaxed);
		g_stats.duplicates.store(a_kept->duplicates, std::memory_order_relaxed);
		g_stats.seeded.fetch_add(a_kept->seeded, std::memory_order_relaxed);
		g_stats.keptNs.fetch_add(a_kept->buildNs, std::memory_order_relaxed);
		AddMax(g_stats.keptMaxNs, a_kept->buildNs);
		SeededSet() = a_kept;
		KeptSlot().store(std::move(a_kept), std::memory_order_release);
	}

	const SceneTable* Read(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Reads(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	const SceneTable* Observed(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Observes(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	void NoteRead(bool a_record) noexcept
	{
		(a_record ? g_stats.readRecord : g_stats.readLive).fetch_add(1, std::memory_order_relaxed);
	}

	void NoteFade(const void* a_fadeNode)
	{
		if (!a_fadeNode || !Publishing())
			return;
		g_stats.fadeNotes.fetch_add(1, std::memory_order_relaxed);
		if (!FrameAnchors::IsMainThread())
			g_stats.fadeNotesOff.fetch_add(1, std::memory_order_relaxed);
		// The writer just wrote the node: its fade values are read now, on its thread, under the record's lock.
		Nodes().Refresh(
			a_fadeNode, [&](NodeValues& a_values) {
				const auto* bytes = static_cast<const std::byte*>(a_fadeNode);
				const float fade = *reinterpret_cast<const float*>(bytes + 0x130);
				const std::uint8_t type = *reinterpret_cast<const std::uint8_t*>(bytes + 0x153);
				const bool ignore = static_cast<const RE::NiAVObject*>(a_fadeNode)->GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade);
				const bool changed = a_values.currentFade != fade || a_values.lodType != type || a_values.ignoreFade != ignore;
				a_values.currentFade = fade;
				a_values.lodType = type;
				a_values.ignoreFade = ignore;
				return changed;
			},
			true);
	}

	void NoteUpdate(const SceneCapture::Update& a_update)
	{
		if (!Publishing())
			return;
		using NodeField = SceneCapture::NodeRecord::Field;
		using PropertyField = SceneCapture::PropertyRecord::Field;
		using GeometryField = SceneCapture::GeometryRecord::Field;
		const auto seq = NextSeq();
		g_stats.updates.fetch_add(1, std::memory_order_relaxed);
		const auto fields = a_update.fields;
		if (const auto* node = std::get_if<SceneCapture::NodeRecord>(&a_update.record)) {
			const bool fade = fields & (NodeField::kFadeCurrent | NodeField::kFadeLevel | NodeField::kFadeDoor);
			const bool type = fields & (NodeField::kFadeNear | NodeField::kFadeFar | NodeField::kFade109 | NodeField::kFadeType);
			const bool flags = fields & (NodeField::kHidden | NodeField::kFlags);
			if (!fade && !type && !flags)
				return;
			// Applied as it comes: the update was captured on its writer's thread right after the write, and a node's bound and fade
			// fields have different writers, so one order for the record would drop one of them.
			Nodes().Refresh(
				node->key, [&](NodeValues& a_values) {
					const auto before = a_values;
					if (fade)
						a_values.currentFade = node->currentFade;
					if (type)
						a_values.lodType = (a_values.lodType & 0xF0) | node->fadeType;
					if (flags)
						a_values.ignoreFade = (node->flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kIgnoreFade)) != 0;
					return std::memcmp(&before, &a_values, sizeof(before)) != 0;
				},
				fade || type);
			return;
		}
		if (const auto* property = std::get_if<SceneCapture::PropertyRecord>(&a_update.record)) {
			if (!(fields & (PropertyField::kFlags | PropertyField::kFadeNode | PropertyField::kMaterial | PropertyField::kMaterialAlpha)))
				return;
			const void* fadeBefore = nullptr;
			const bool watched = Properties().Write(property->key, seq, [&](PropertyValues& a_values) {
				const auto before = a_values;
				fadeBefore = a_values.fadeNode;
				if (fields & PropertyField::kFlags)
					a_values.flags = property->flags;
				if (fields & PropertyField::kFadeNode)
					a_values.fadeNode = property->fadeNode;
				if (fields & (PropertyField::kMaterial | PropertyField::kMaterialAlpha))
					a_values.materialAlpha = property->materialAlpha;
				return std::memcmp(&before, &a_values, sizeof(before)) != 0;
			});
			// A new fade node is read now, on the writer's thread, where the property names it.
			if (watched && (fields & PropertyField::kFadeNode) && property->fadeNode && property->fadeNode != fadeBefore && !Nodes().Watched(property->fadeNode)) {
				g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
				WatchNode(static_cast<const RE::NiAVObject*>(property->fadeNode), 0);
			}
			return;
		}
		if (const auto* alpha = std::get_if<SceneCapture::AlphaRecord>(&a_update.record)) {
			if (fields & SceneCapture::AlphaRecord::kFlags)
				Alphas().Write(alpha->key, seq, [&](AlphaValues& a_values) {
					const bool changed = a_values.flags != alpha->flags;
					a_values.flags = alpha->flags;
					return changed;
				});
			return;
		}
		if (const auto* geometry = std::get_if<SceneCapture::GeometryRecord>(&a_update.record)) {
			if (!(fields & (GeometryField::kProperty | GeometryField::kAlpha | GeometryField::kLayer)))
				return;
			const void* layer = geometry->Layer();
			const bool watched = Geometries().Write(geometry->key, seq, [&](GeometryValues& a_values) {
				const GeometryValues before = a_values;
				if (fields & GeometryField::kProperty)
					a_values.property = geometry->property;
				if (fields & GeometryField::kAlpha)
					a_values.alpha = geometry->alpha;
				if (fields & GeometryField::kLayer)
					a_values.layer = layer;
				return before.property != a_values.property || before.alpha != a_values.alpha || before.layer != a_values.layer;
			});
			if (!watched)
				return;
			// A swapped-in property or alpha is watched from now, read on the writer's thread where the geometry holds it.
			const auto watch = [&](const void* a_key, bool a_alpha) {
				if (!a_key)
					return;
				if (a_alpha ? Alphas().Watched(a_key) : Properties().Watched(a_key))
					return;
				g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
				if (a_alpha)
					WatchAlpha(static_cast<const RE::NiAlphaProperty*>(a_key), 0);
				else
					WatchProperty(static_cast<const RE::BSShaderProperty*>(a_key), 0);
			};
			watch(geometry->property, false);
			watch(layer, false);
			watch(geometry->alpha, true);
		}
	}

	namespace
	{
		// The Particles job: the keys its systems' updates named, published at its end.
		std::atomic<std::uint32_t> g_inParticlesJob{ 0 };
		std::mutex g_particleLock;
		std::vector<const void*> g_particleKeys;
		std::atomic<std::uint64_t> g_particleJobs{ 0 }, g_particleKeysPublished{ 0 };

		/** @brief The keys a particle system's watched ancestors answer to: its reference, or every node above it when there is none. */
		void ParticleKeys(const RE::NiAVObject& a_system, std::vector<const void*>& a_out)
		{
			for (const RE::NiAVObject* at = &a_system; at; at = at->parent)
				if (const void* owner = at->GetUserData()) {
					a_out.push_back(owner);
					return;
				}
			for (const RE::NiAVObject* at = a_system.parent; at; at = at->parent)
				a_out.push_back(at);
		}

		void OnParticlesJob(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (SceneWriter::IsPre(a_event)) {
				g_inParticlesJob.fetch_add(1, std::memory_order_acq_rel);
				return;
			}
			g_inParticlesJob.fetch_sub(1, std::memory_order_acq_rel);
			g_particleJobs.fetch_add(1, std::memory_order_relaxed);
			std::vector<const void*> keys;
			{
				const std::scoped_lock lock(g_particleLock);
				keys.swap(g_particleKeys);
			}
			std::ranges::sort(keys);
			keys.erase(std::ranges::unique(keys).begin(), keys.end());
			g_particleKeysPublished.fetch_add(keys.size(), std::memory_order_relaxed);
			t_boundSource = 3;
			for (const void* key : keys)
				PublishBounds(key);
			t_boundSource = 2;
		}
	}

	namespace
	{
		std::atomic<std::uint64_t> g_rootUpdates{ 0 };

		/**
		* @brief One animated reference root's world update (SWF_HOOK_UPDATE_CELL_NODE), queued by Animated cell object update: it writes the
		* subtree's bounds, particle effects' roots among them. The job lets go of its reference at its end, so PRE holds one for POST.
		*/
		void OnUpdateCellNode(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* node = SceneWriter::Arg<RE::NiAVObject*>(a_event, 0);
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = 0;
				if (!node)
					return;
				const void* owner = node->GetUserData();
				{
					std::shared_lock lock(g_boundLock);
					if (!g_boundKeys.contains(node) && (!owner || !g_boundKeys.contains(owner)))
						return;
				}
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(new RE::NiPointer<RE::NiAVObject>(node));
				return;
			}
			auto* held = reinterpret_cast<RE::NiPointer<RE::NiAVObject>*>(a_scratch[0]);
			if (!held)
				return;
			g_rootUpdates.fetch_add(1, std::memory_order_relaxed);
			t_boundSource = 0;
			PublishBounds(held->get());
			if (const void* owner = (*held)->GetUserData())
				PublishBounds(owner);
			t_boundSource = 2;
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(*held)));
			delete held;
		}
	}

	void NoteParticleSystem(const RE::NiAVObject* a_system)
	{
		if (!a_system || !Publishing())
			return;
		thread_local std::vector<const void*> t_keys;
		t_keys.clear();
		ParticleKeys(*a_system, t_keys);
		if (g_inParticlesJob.load(std::memory_order_acquire)) {
			const std::scoped_lock lock(g_particleLock);
			g_particleKeys.insert(g_particleKeys.end(), t_keys.begin(), t_keys.end());
			return;
		}
		for (const void* key : t_keys)
			PublishBounds(key);
	}

	void SubscribeWriters()
	{
		if (!Publishing())
			return;
		const auto* api = SceneWriter::Api();
		if (!api || api->abiMinor < 7 || !SceneWriter::SubscribeCall(SWF_HOOK_PARTICLES_JOB, &OnParticlesJob, SWF_PHASE_PRE | SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_UPDATE_CELL_NODE, &OnUpdateCellNode, SWF_PHASE_PRE | SWF_PHASE_POST))
			::RenderGraph::Fatal("simulation snapshot", "the scene family needs SceneWriterFramework's particles job and root update (ABI minor 7)");
	}

	void NoteMaterialAlpha(const void* a_property, float a_alpha)
	{
		if (!a_property || !Publishing())
			return;
		const auto seq = NextSeq();
		Properties().Write(a_property, seq, [&](PropertyValues& a_values) {
			const bool changed = a_values.materialAlpha != a_alpha;
			a_values.materialAlpha = a_alpha;
			return changed;
		});
	}

	void PublishBounds(const void* a_key)
	{
		if (!a_key || !Publishing())
			return;
		std::shared_lock lock(g_boundLock);
		const auto it = g_boundKeys.find(a_key);
		if (it == g_boundKeys.end())
			return;
		g_stats.boundPublishes.fetch_add(1, std::memory_order_relaxed);
		g_stats.boundsRead.fetch_add(it->second.size(), std::memory_order_relaxed);
		for (const void* node : it->second)
			// Read under the record's lock: of two publishers of one bound, the later reader writes last.
			Nodes().Refresh(node, [&](NodeValues& a_values) {
				const auto& bound = static_cast<const RE::NiAVObject*>(node)->worldBound;
				const float values[4]{ bound.center.x, bound.center.y, bound.center.z, bound.radius };
				a_values.boundSource = t_boundSource;
				a_values.boundThread = static_cast<std::uint32_t>(::GetCurrentThreadId());
				if (std::memcmp(a_values.bound, values, sizeof(values)) == 0)
					return false;
				std::memcpy(a_values.bound, values, sizeof(values));
				return true;
			});
	}

	void NoteStructure(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_attached, bool a_inWorld)
	{
		// Out of the world too: a reference's 3D leaves the world whole, then its subtree is taken apart outside it.
		(void)a_inWorld;
		if (!a_child || !Publishing())
			return;
		// A watched node attached elsewhere (an arrow stuck in an actor) answers to its new parent's references: keyed again, read now.
		if (a_attached)
			RekeyNode(a_child);
		const auto start = NowNs();
		const void* skip = a_attached ? nullptr : a_child;
		std::vector<const void*> sortNodes;
		std::vector<Walked> walked;
		{
			const std::shared_lock lock(g_structureLock);
			if (g_structures.empty())
				return;
			// The ordered and fade nodes at or above the parent: the ordinals under them change.
			for (std::uint32_t depth = 0; a_parent && depth < Engine::kMaxParentDepth; ++depth, a_parent = a_parent->parent)
				if (g_sorted.contains(a_parent))
					sortNodes.push_back(a_parent);
			// The edit moves the watched geometries under the child (or the child itself): their walks are made again, a detach's ending
			// at the child.
			if (const auto it = g_under.find(a_child); it != g_under.end())
				for (const void* geometry : it->second)
					walked.push_back({ geometry, {} });
			if (g_structures.contains(a_child))
				walked.push_back({ a_child, {} });
			for (auto& [geometry, structure] : walked)
				structure.geometry = g_structures.find(geometry)->second.geometry;
		}
		if (sortNodes.empty() && walked.empty())
			return;
		g_stats.edits.fetch_add(1, std::memory_order_relaxed);
		std::erase_if(walked, [](const Walked& a_walked) { return !a_walked.structure.geometry; });
		for (auto& [geometry, structure] : walked) {
			WalkChain(*structure.geometry, structure, skip);
			if (structure.ordered) {
				sortNodes.push_back(structure.ordered);
				WatchNode(static_cast<const RE::NiAVObject*>(structure.ordered), 0);
			}
			for (const auto& [node, index] : structure.fadeNodes)
				sortNodes.push_back(node);
		}
		g_stats.editWalks.fetch_add(walked.size(), std::memory_order_relaxed);
		std::ranges::sort(sortNodes);
		sortNodes.erase(std::ranges::unique(sortNodes).begin(), sortNodes.end());
		std::vector<std::pair<const void*, Ordinals>> ordinals(sortNodes.size());
		for (std::size_t i = 0; i < sortNodes.size(); ++i) {
			ordinals[i].first = sortNodes[i];
			OrdinalsUnder(*static_cast<const RE::NiNode*>(sortNodes[i]), skip, ordinals[i].second);
		}
		g_stats.editOrdinals.fetch_add(sortNodes.size(), std::memory_order_relaxed);
		LinkWalked(walked, ordinals, 0, true);
		const auto ns = NowNs() - start;
		g_stats.editNs.fetch_add(ns, std::memory_order_relaxed);
		AddMax(g_stats.editMaxNs, ns);
	}

	namespace
	{
		struct GroupEdits
		{
			std::atomic<std::uint64_t> main{ 0 }, other{ 0 };
		} g_groupEdits;
	}

	void NoteGroupEdit(bool a_mainThread) noexcept
	{
		if (Publishing())
			(a_mainThread ? g_groupEdits.main : g_groupEdits.other).fetch_add(1, std::memory_order_relaxed);
	}

	void Observe(const SceneTable* a_table, Site a_site, const RE::BSGeometry& a_geometry, const void* a_listedRoot, const float* a_half,
		const float* a_layerFade, bool a_mainOnly)
	{
		const auto site = static_cast<std::size_t>(a_site);
		const std::size_t pass = a_mainOnly ? 1 : 0;
		g_stats.checked[site][pass].fetch_add(1, std::memory_order_relaxed);
		const auto* record = a_table ? a_table->Find(&a_geometry, a_listedRoot) : nullptr;
		if (!record) {
			g_stats.noRecord[site][pass].fetch_add(1, std::memory_order_relaxed);
			return;
		}
		std::array<bool, kFields> differs{};
		differs[kSunBound] = Differs(a_half + kSun, record->half + kSun, 4);
		differs[kFadeCentre] = Differs(a_half + kFade, record->half + kFade, 3);
		differs[kFadeBits] = Differs(a_half + kFade + 3, record->half + kFade + 3, 1);
		if (a_site == Site::Item) {
			differs[kSortCentre] = Differs(a_half + kSort, record->half + kSort, 3);
			differs[kSortKey] = Differs(a_half + kSort + 3, record->half + kSort + 3, 1);
		}
		if (a_layerFade)
			differs[kLayerFade] = Differs(a_layerFade, record->layerFade, 4);
		if (std::ranges::none_of(differs, [](bool a_differs) { return a_differs; }))
			return;
		g_stats.mismatched[site][pass].fetch_add(1, std::memory_order_relaxed);
		for (std::size_t f = 0; f < kFields; ++f)
			if (differs[f])
				g_fields[f][pass].fetch_add(1, std::memory_order_relaxed);
		// Examples name lane passes only: a main-only pass's difference is the sealed step's lag.
		if (a_mainOnly)
			return;
		std::unique_lock lock(g_examplesLock, std::try_to_lock);
		if (!lock || g_examples >= kMaxExamples)
			return;
		// At most three examples a reference, so one stale actor does not hide the rest.
		const auto owner = OwnerOf(&a_geometry);
		static ankerl::unordered_dense::map<std::string, std::uint32_t> perOwner;
		if (++perOwner[owner] > 3)
			return;
		++g_examples;
		std::string fields;
		for (std::size_t f = 0; f < kFields; ++f)
			if (differs[f])
				fields += fmt::format("{}{}", fields.empty() ? "" : ",", kFieldNames[f]);
		const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		if (const auto* fadeNode = property ? property->fadeNode : nullptr) {
			const auto* node = reinterpret_cast<const std::byte*>(fadeNode);
			NodeValues kept;
			const bool watched = Nodes().Get(fadeNode, kept);
			logger::info("[SimPub] scene observe: fade node {} of '{}': currentFade {:.3f} (record {}), LOD +0x153 {:02X} (record {:02X}), bound centre ({:.2f} {:.2f} {:.2f})",
				fmt::ptr(fadeNode), NameOf(&a_geometry), *reinterpret_cast<const float*>(node + 0x130), watched ? fmt::format("{:.3f}", kept.currentFade) : std::string("none"),
				*reinterpret_cast<const std::uint8_t*>(node + 0x153), kept.lodType, kept.bound[0], kept.bound[1], kept.bound[2]);
		}
		logger::info("[SimPub] scene observe: {} '{}' under '{}' ({}) differs from the step in {} ({} pass): live sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} "
					 "{:.3f} {:.2f}) sort ({:.3f} {:.3f} {:.3f} {:08X}); record sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} {:.3f} {:.2f}) sort ({:.3f} "
					 "{:.3f} {:.3f} {:08X})",
			a_site == Site::Item ? "item" : "root dependent", NameOf(&a_geometry), NameOf(static_cast<const RE::NiAVObject*>(a_listedRoot)), OwnerOf(&a_geometry), fields,
			a_mainOnly ? "main-only" : "lane", a_half[0], a_half[1], a_half[2], a_half[3], a_half[4], a_half[5], a_half[6], a_half[7], a_half[8], a_half[9],
			a_half[10], std::bit_cast<std::uint32_t>(a_half[11]), record->half[0], record->half[1], record->half[2], record->half[3], record->half[4],
			record->half[5], record->half[6], record->half[7], record->half[8], record->half[9], record->half[10], std::bit_cast<std::uint32_t>(record->half[11]));
	}

	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out)
	{
		const auto* niLight = a_light.light.get();
		if (!niLight)
			return false;
		if (MainOwned(niLight)) {
			g_lights.readMain.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		const auto step = Simulation::Publication::Newest();
		const auto* table = step ? step->Table<SceneTable>() : nullptr;
		const auto* lights = table ? table->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneTable::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			g_lights.readNoRecord.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		a_out = it->second;
		g_lights.readRecord.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void ObserveLight(const RE::BSLight& a_light)
	{
		const auto* niLight = a_light.light.get();
		if (!niLight)
			return;
		LightOwner owner = kOwnerNone;
		for (const RE::NiAVObject* at = niLight; at; at = at->parent)
			if (auto* reference = at->GetUserData()) {
				owner = reference == RE::PlayerCharacter::GetSingleton() ? kOwnerPlayer : reference->Is(RE::FormType::ActorCharacter) ? kOwnerActor : kOwnerReference;
				break;
			}
		g_lightObserve.checked[owner].fetch_add(1, std::memory_order_relaxed);
		const auto step = Simulation::Publication::Newest();
		const auto* table = step ? step->Table<SceneTable>() : nullptr;
		const auto* lights = table ? table->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneTable::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			g_lightObserve.noRecord[owner].fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto& record = it->second;
		const auto live = RecordOf(a_light, *niLight);
		std::array<bool, kLightFields> differs{};
		differs[kLightPosition] = Differs(live.position, record.position, 3);
		differs[kLightRadius] = live.radius != record.radius;
		differs[kLightFade] = live.fade != record.fade;
		differs[kLightDiffuse] = Differs(live.diffuse, record.diffuse, 3);
		differs[kLightDimmer] = live.lodDimmer != record.lodDimmer;
		differs[kLightHidden] = live.hidden != record.hidden;
		if (std::ranges::none_of(differs, [](bool a_differs) { return a_differs; }))
			return;
		g_lightObserve.mismatched[owner].fetch_add(1, std::memory_order_relaxed);
		for (std::size_t f = 0; f < kLightFields; ++f)
			if (differs[f])
				g_lightObserve.fields[f].fetch_add(1, std::memory_order_relaxed);
		std::unique_lock lock(g_examplesLock, std::try_to_lock);
		if (!lock || g_examples >= kMaxExamples)
			return;
		++g_examples;
		std::string fields;
		for (std::size_t f = 0; f < kLightFields; ++f)
			if (differs[f])
				fields += fmt::format("{}{}", fields.empty() ? "" : ",", kLightFieldNames[f]);
		logger::info("[SimPub] scene observe: light '{}' ({} {}) differs from the step in {}: live pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} dimmer {:.3f}; "
					 "record pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} dimmer {:.3f}",
			NameOf(niLight), kLightOwnerNames[owner], OwnerOf(niLight), fields, live.position[0], live.position[1], live.position[2], live.radius, live.fade,
			live.lodDimmer, record.position[0], record.position[1], record.position[2], record.radius, record.fade, record.lodDimmer);
	}

	std::string Stats()
	{
		const auto load = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
		const auto mean = [](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? a_ns / 1000.0 / a_count : 0.0; };
		const auto seals = load(g_stats.seals), keptSets = load(g_stats.keptSets), installs = load(g_stats.installs), takes = load(g_stats.takes);
		std::string out = fmt::format("{} kept sets handed over ({:.1f} us mean, {:.1f} us max to make and seed; {} geometries in the last, {} kept twice, {} entries seeded), "
									  "{} seals ({:.1f} us mean, {:.1f} us max on the main thread: {:.1f} us the lights, {:.1f} us the dirty keys; {} entries composed again), {} kept sets installed ({:.1f} us mean, "
									  "{:.1f} us max; {} entries composed there), {} tables made, {} keys changed, {} compositions missing a record, {} records pruned",
			keptSets, mean(load(g_stats.keptNs), keptSets), load(g_stats.keptMaxNs) / 1000.0, load(g_stats.entries), load(g_stats.duplicates), load(g_stats.seeded), seals,
			mean(load(g_stats.sealNs), seals), load(g_stats.sealMaxNs) / 1000.0, mean(load(g_stats.sealLightsNs), seals), mean(load(g_stats.sealDirtyNs), seals), load(g_stats.sealComposed), installs, mean(load(g_stats.installNs), installs),
			load(g_stats.installMaxNs) / 1000.0, load(g_stats.installComposed), load(g_stats.tablesMade), load(g_stats.changed), load(g_stats.missing), load(g_stats.pruned));
		out += fmt::format("; takes: {} ({:.1f} us mean; {} entries composed again, the player's and projectiles' {}), {} tables made, {} keys changed", takes,
			mean(load(g_stats.takeNs), takes), load(g_stats.takeComposed), load(g_stats.mainEntries), load(g_stats.mainTables), load(g_stats.mainChanged));
		out += fmt::format("; events: {} scene updates, {} fade notes ({} off the main thread), {} bound publishes ({} bounds read), {} child edits ({} walks, {} "
						   "ordinal passes, {:.1f} us mean, {:.1f} us max), {} watched late; records: {} nodes, {} properties, {} alphas, {} geometries",
			load(g_stats.updates), load(g_stats.fadeNotes), load(g_stats.fadeNotesOff), load(g_stats.boundPublishes), load(g_stats.boundsRead), load(g_stats.edits),
			load(g_stats.editWalks), load(g_stats.editOrdinals), mean(load(g_stats.editNs), load(g_stats.edits)), load(g_stats.editMaxNs) / 1000.0,
			load(g_stats.watchedLate), Nodes().Size(), Properties().Size(), Alphas().Size(), Geometries().Size());
		if (Simulation::Publication::Reads(Family::Scene))
			out += fmt::format(", read {} other halves from records and {} live (no record); lights: {} from records, {} the main thread's read live, {} with no record read live",
				load(g_stats.readRecord), load(g_stats.readLive), load(g_lights.readRecord), load(g_lights.readMain), load(g_lights.readNoRecord));
		if (Simulation::Publication::Observes(Family::Scene))
			out += fmt::format("; observe bounds at the seal: {} checked, {} stale (last written by a watch {}, a publish {}, the particles job {}, a root update {})",
				g_boundChecks.load(std::memory_order_relaxed), g_boundStale.load(std::memory_order_relaxed), g_boundStaleBySource[1].load(std::memory_order_relaxed),
				g_boundStaleBySource[2].load(std::memory_order_relaxed), g_boundStaleBySource[3].load(std::memory_order_relaxed), g_boundStaleBySource[0].load(std::memory_order_relaxed));
		out += fmt::format("; particles jobs {} ({} keys published at their end), {} watched root updates", g_particleJobs.load(std::memory_order_relaxed),
			g_particleKeysPublished.load(std::memory_order_relaxed), g_rootUpdates.load(std::memory_order_relaxed));
		out += fmt::format("; in-world attaches and detaches while an update's copy group ran: {} on the main thread, {} on others", load(g_groupEdits.main),
			load(g_groupEdits.other));
		if (Simulation::Publication::Observes(Family::Scene)) {
			static constexpr std::array<const char*, 2> kSites{ "items", "root dependents" };
			for (std::size_t site = 0; site < 2; ++site)
				out += fmt::format("; observe {}: lane passes {} checked, {} no record, {} differ; main-only passes {} checked, {} no record, {} differ", kSites[site],
					load(g_stats.checked[site][0]), load(g_stats.noRecord[site][0]), load(g_stats.mismatched[site][0]), load(g_stats.checked[site][1]),
					load(g_stats.noRecord[site][1]), load(g_stats.mismatched[site][1]));
			out += "; fields differing (lane/main-only):";
			for (std::size_t f = 0; f < kFields; ++f)
				out += fmt::format(" {} {}/{}", kFieldNames[f], load(g_fields[f][0]), load(g_fields[f][1]));
			out += fmt::format("; lights: {} sealed; checked/no record/differ by owner:", load(g_lights.sealed));
			for (std::size_t o = 0; o < kLightOwners; ++o)
				out += fmt::format(" {} {}/{}/{}", kLightOwnerNames[o], load(g_lightObserve.checked[o]), load(g_lightObserve.noRecord[o]), load(g_lightObserve.mismatched[o]));
			out += "; light fields differing:";
			for (std::size_t f = 0; f < kLightFields; ++f)
				out += fmt::format(" {} {}", kLightFieldNames[f], load(g_lightObserve.fields[f]));
		}
		return out;
	}
}
