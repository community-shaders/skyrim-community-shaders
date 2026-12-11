// The simulation publication's scene family: the placement rows' other half, kept from events and composed at the lane's seal. See
// ScenePublish.h and docs/development/plans/snapevent.md.

#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"

#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AlwaysRender.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CullInputs.h"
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
#include <cmath>
#include <cstring>
#include <deque>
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

		/** @brief Records are seeded at in-world attaches whenever the publication runs: the sampling job reads no engine (observe checks them). */
		bool SeedsAtAttach()
		{
			return Publishing();
		}

		// ---- The records: the other half's inputs, written by the events on their threads ----

		// The order of writes to a record: taken before the values are read, so a slow read never comes out newest.
		std::atomic<std::uint64_t> g_seq{ 0 };
		std::uint64_t NextSeq() { return g_seq.fetch_add(1, std::memory_order_acq_rel) + 1; }
		// Observe's diagnostics: what is publishing bounds on this thread (2 a writer's publish, 3 the particles job's end, 0 a root update).
		thread_local std::uint8_t t_boundSource = 2;

		/** @brief A record changed: the composer composes the entries that read it, off the main thread. Defined with the composer. */
		void Wake();

		/** @brief Which dirty keys a drain takes. */
		enum class Drain : std::uint8_t
		{
			Fade,     // a take's: the fade-dirty keys
			Changed,  // the composer's: every other record change
			All       // the seal's: both
		};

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
			// The property's shading inputs (FrameValues' shading rows), written by PublishShading without an order: each write
			// reads them live under the record's lock.
			LightingShadingInputs shading;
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
				bool world = false;      // seeded at an in-world attach and not detached since: kept from a prune
				std::uint32_t users = 0;  // in-world geometries that use it (a shared property or alpha): the world's while any does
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
				Mark(shard, a_key, a_fade);
				return true;
			}

			/**
			* @brief a_write(values) when the key is watched, under the record's lock and newest by definition: for a value a_write reads live
			* itself, so two publishers of one value write in the order they read it.
			*/
			/**
			* @brief a_write(values) when the key is watched and the world's, under the record's lock, with neither an order nor a compose
			* mark: for values no compose reads, which a_write reads live itself. Only the world's: a record kept past its object may name
			* an address the engine reuses for one it is still constructing.
			*/
			template <class F>
			bool TouchWorld(const void* a_key, F&& a_write)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end() || !it->second.world)
					return false;
				a_write(it->second.values);
				return true;
			}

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
					Mark(shard, a_key, a_fade);
				return true;
			}

			/** @brief Marks a watched record seeded at an attach (true) or left with the world (false). */
			void SetWorld(const void* a_key, bool a_world)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				if (const auto it = shard.map.find(a_key); it != shard.map.end())
					it->second.world = a_world;
			}

			/** @brief One more in-world geometry uses a_key (watched): it is the world's. */
			void AddUser(const void* a_key)
			{
				if (!a_key)
					return;
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				if (const auto it = shard.map.find(a_key); it != shard.map.end()) {
					++it->second.users;
					it->second.world = true;
				}
			}

			/** @brief One in-world geometry less uses a_key. True when none does any more: it is no longer the world's. */
			bool RemoveUser(const void* a_key)
			{
				if (!a_key)
					return false;
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end())
					return false;
				if (it->second.users && --it->second.users)
					return false;
				it->second.world = false;
				return true;
			}

			/** @brief Drops a_key's record when no kept set watched it. True when it went. */
			bool DropUnkept(const void* a_key)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end() || it->second.kept)
					return false;
				shard.map.erase(it);
				return true;
			}

			/**
			* @brief a_key's record leaves the world: no longer the world's, and dropped when no kept set watched it. True, with its values in
			* a_out, when it was the world's and written. Under one lock: an in-world detach leaves thousands of records at once.
			*/
			bool Leave(const void* a_key, V& a_out)
			{
				auto& shard = ShardOf(a_key);
				const std::scoped_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				if (it == shard.map.end())
					return false;
				const bool was = it->second.world && it->second.seq;
				if (was)
					a_out = it->second.values;
				it->second.world = false;
				if (!it->second.kept)
					shard.map.erase(it);
				return was;
			}

			/** @brief Whether a_key's record is the world's (seeded at an in-world attach, not detached since). */
			bool IsWorld(const void* a_key)
			{
				auto& shard = ShardOf(a_key);
				const std::shared_lock lock(shard.lock);
				const auto it = shard.map.find(a_key);
				return it != shard.map.end() && it->second.world;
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

			/** @brief Takes the dirty keys a_drain names. Only the shards marked since the last drain are locked. */
			void TakeDirty(std::vector<const void*>& a_out, Drain a_drain)
			{
				const std::uint32_t mask = (a_drain != Drain::Changed ? fadeMask.exchange(0, std::memory_order_acq_rel) : 0u) |
				                           (a_drain != Drain::Fade ? dirtyMask.exchange(0, std::memory_order_acq_rel) : 0u);
				for (std::uint32_t bits = mask; bits; bits &= bits - 1) {
					auto& shard = shards[std::countr_zero(bits)];
					const std::scoped_lock lock(shard.lock);
					if (a_drain != Drain::Changed) {
						a_out.insert(a_out.end(), shard.fadeDirty.begin(), shard.fadeDirty.end());
						shard.fadeDirty.clear();
					}
					if (a_drain != Drain::Fade) {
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
						if (it->second.kept < a_kept && !it->second.world && !a_keep.contains(it->first)) {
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
			/** @brief a_key goes on its shard's dirty list (the shard's lock held) and the shard is marked; a changed key wakes the composer. */
			void Mark(Shard& a_shard, const void* a_key, bool a_fade)
			{
				(a_fade ? a_shard.fadeDirty : a_shard.dirty).push_back(a_key);
				const auto bit = 1u << static_cast<std::uint32_t>(&a_shard - shards.data());
				if (a_fade) {
					fadeMask.fetch_or(bit, std::memory_order_acq_rel);
					return;
				}
				dirtyMask.fetch_or(bit, std::memory_order_acq_rel);
				Wake();
			}
			std::array<Shard, 32> shards;
			// Shards with fade-dirty or changed keys since the last drain. A bit is set after the key is listed, and a drain clears it before
			// it locks the shard, so a key listed after the drain's lock keeps its bit.
			std::atomic<std::uint32_t> fadeMask{ 0 }, dirtyMask{ 0 };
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

		/** @brief A portal gate on a structure's chain (GateNode), by its place in the chain. */
		struct GateAt
		{
			std::uint16_t at = 0;  // its index in Structure::chain
			GateNode::Kind kind = GateNode::Kind::Room;
			std::uint8_t cullingMode = 0;
			bool shape = false;
		};

		/** @brief A watched geometry's place in the scene: what its forward sort and the portal culls (GateFactsOf) need. */
		struct Structure
		{
			RE::NiPointer<RE::BSGeometry> geometry;  // held: an edit's walk reads it
			const void* ordered = nullptr;           // the nearest BSOrderedNode above it
			std::uint32_t orderedIndex = kNotFound;  // its ordinal under `ordered`
			// The BSFadeNodes on its chain with its ordinal under each: its property's fade node sorts it when no ordered node does.
			std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;
			std::vector<const void*> chain;   // its parents, nearest first
			std::vector<GateAt> gates;        // the rooms, portal shared nodes and multibound nodes in chain, nearest first
			std::vector<const void*> owners;  // the references on its chain, its own included, nearest first (keys)
			RE::FormType ownerType = RE::FormType::None;  // the nearest reference's form type
			RE::FormID ownerID = 0;                       // and its form ID
			bool mainOwned = false;           // its reference is the player or a projectile (written on the main thread)
			bool world = false;              // seeded at an in-world attach and not detached since: kept from a prune
			std::uint64_t kept = 0;
		};
		// Structures, and the indexes an edit finds the geometries it changes through. Edits take it unique; the seal shared.
		std::shared_mutex g_structureLock;
		ankerl::unordered_dense::map<const void*, Structure> g_structures;
		// node -> watched geometries with it on their chain. Sets: a cell's nodes are on thousands of chains once the world is seeded.
		ankerl::unordered_dense::map<const void*, ankerl::unordered_dense::set<const void*>> g_under;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_sorted;  // ordered or fade node -> geometries with an ordinal under it
		std::vector<const void*> g_structureDirty;
		// move key -> watched geometries it names (StructureKeys), for the placements a writer's publish takes again. Under g_structureLock.
		ankerl::unordered_dense::map<const void*, ankerl::unordered_dense::set<const void*>> g_placementKeys;

		/** @brief The move keys a structure's writers publish under: the geometry, its references (or every node above it when it has none) and its ordered node. */
		void StructureKeys(const void* a_geometry, const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			a_out.push_back(a_geometry);
			a_out.insert(a_out.end(), a_structure.owners.begin(), a_structure.owners.end());
			if (a_structure.owners.empty())
				a_out.insert(a_out.end(), a_structure.chain.begin(), a_structure.chain.end());
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			std::ranges::sort(a_out);
			a_out.erase(std::ranges::unique(a_out).begin(), a_out.end());
		}

		// ---- Placements: the in-world geometries' transform halves, taken in write hooks ----

		struct PlacementEntry
		{
			Placement values;
			bool read = false;  // read since its last take: a second read finds it settled
			// The take holds the place the engine's world update wrote. A seed taken before that update (SeedAttached) does not: it
			// is Pending until a write hook takes it again.
			bool worldUpdated = true;
		};
		struct PlacementShard
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const void*, PlacementEntry> map;
		};
		std::array<PlacementShard, 32> g_placements;
		std::atomic<PlacementSampler> g_placementSampler{ nullptr };
		PlacementShard& PlacementShardOf(const void* a_geometry) { return g_placements[(reinterpret_cast<std::uintptr_t>(a_geometry) >> 5) % g_placements.size()]; }

		/**
		* @brief Whether a_structure's placement carries its skin's palette: every skin. An actor's record carries only the geometries
		* FrameValues keyed as movers; its written skins read the placement's.
		*/
		bool CarriesPalette(const Structure& a_structure)
		{
			return a_structure.geometry && a_structure.geometry->GetGeometryRuntimeData().skinInstance;
		}

		/**
		* @brief Whether a_geometry's skin bones may be read: when a reference owns its chain, only while the geometry is under that
		* reference's current 3D (Engine::Lifetime::SkinBonesReadable, as Actors::Publish checks). In a write hook, where the chain is
		* stable and its reference alive.
		*/
		bool PaletteReadable(const RE::BSGeometry& a_geometry)
		{
			const RE::TESObjectREFR* owner = Engine::Lifetime::ReferenceOf(a_geometry);
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* node = a_geometry.parent; !owner && node && depth < Engine::kMaxParentDepth; node = node->parent, ++depth)  // lifetime-ok: TakePlacement's callers are write hooks (HookScope) on a held in-world geometry
				owner = Engine::Lifetime::ReferenceOf(*node);
			return !owner || Engine::Lifetime::SkinBonesReadable(a_geometry, *owner);
		}

		/**
		* @brief Takes a_geometry's placement now, and its palette when a_palette. In a write hook, with the geometry alive. a_seed makes the
		* record; otherwise only a held one is taken. A skin kept from its reference's earlier 3D names bones in that 3D's freed skeleton:
		* it gets no palette. a_worldUpdated: the engine's world update has written the place (false only for a seed taken before it).
		*/
		void TakePlacement(const RE::BSGeometry& a_geometry, bool a_seed, bool a_palette, bool a_worldUpdated = true)
		{
			const auto sample = g_placementSampler.load(std::memory_order_acquire);
			if (!sample)
				return;
			auto& shard = PlacementShardOf(&a_geometry);
			const std::scoped_lock lock(shard.lock);
			auto it = shard.map.find(&a_geometry);
			if (it == shard.map.end()) {
				if (!a_seed)
					return;
				it = shard.map.try_emplace(&a_geometry).first;
			}
			BindlessPlacement row{};
			auto& values = it->second.values;
			values.previousTransform = sample(a_geometry, row, values.moving, values.drawnIsWorld);
			std::memcpy(values.transform, &row, sizeof(values.transform));
			if (a_palette && PaletteReadable(a_geometry)) {
				// Readers copy the pointer under this shard's lock, so a palette only this entry holds is written in place.
				std::shared_ptr<std::vector<std::array<float, 4>>> palette;
				if (values.palette && values.palette.use_count() == 1)
					palette = std::const_pointer_cast<std::vector<std::array<float, 4>>>(std::move(values.palette));
				else
					palette = std::make_shared<std::vector<std::array<float, 4>>>();
				values.palette.reset();
				if (WriterPublish::SamplePaletteRows(a_geometry, *palette))
					values.palette = std::move(palette);
			} else
				values.palette.reset();
			it->second.read = false;
			it->second.worldUpdated = a_worldUpdated;
		}

		void DropPlacement(const void* a_geometry)
		{
			auto& shard = PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			shard.map.erase(a_geometry);
		}

		template <class Index>
		void Unlink(Index& a_index, const void* a_node, const void* a_geometry)
		{
			if (const auto it = a_index.find(a_node); it != a_index.end()) {
				if constexpr (requires { it->second.contains(a_geometry); })
					it->second.erase(a_geometry);
				else
					std::erase(it->second, a_geometry);
				if (it->second.empty())
					a_index.erase(it);
			}
		}

		void UnlinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			StructureKeys(a_geometry, a_structure, t_keys);
			for (const void* key : t_keys)
				Unlink(g_placementKeys, key, a_geometry);
			for (const void* node : a_structure.chain)
				Unlink(g_under, node, a_geometry);
			if (a_structure.ordered)
				Unlink(g_sorted, a_structure.ordered, a_geometry);
			for (const auto& [node, index] : a_structure.fadeNodes)
				Unlink(g_sorted, node, a_geometry);
		}

		void LinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			StructureKeys(a_geometry, a_structure, t_keys);
			for (const void* key : t_keys)
				g_placementKeys[key].insert(a_geometry);
			for (const void* node : a_structure.chain)
				g_under[node].insert(a_geometry);
			if (a_structure.ordered)
				g_sorted[a_structure.ordered].push_back(a_geometry);
			for (const auto& [node, index] : a_structure.fadeNodes)
				if (node != a_structure.ordered)
					g_sorted[node].push_back(a_geometry);
		}

		/** @brief The sort nodes a structure is linked under in g_sorted: its ordered node and its fade nodes, sorted and unique. */
		void SortNodesOf(const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			for (const auto& [node, index] : a_structure.fadeNodes)
				a_out.push_back(node);
			std::ranges::sort(a_out);
			a_out.erase(std::ranges::unique(a_out).begin(), a_out.end());
		}

		/** @brief Calls a_gone for each value of sorted a_old missing from sorted a_new, and a_came for each of a_new missing from a_old. */
		template <class Gone, class Came>
		void ForDifference(const std::vector<const void*>& a_old, const std::vector<const void*>& a_new, Gone&& a_gone, Came&& a_came)
		{
			auto o = a_old.begin();
			auto n = a_new.begin();
			while (o != a_old.end() || n != a_new.end()) {
				if (n == a_new.end() || (o != a_old.end() && *o < *n))
					a_gone(*o++);
				else if (o == a_old.end() || *n < *o)
					a_came(*n++);
				else
					++o, ++n;
			}
		}

		/**
		* @brief Moves a_geometry's index links from a_old to a_new, with the same result as UnlinkStructure(a_old) then
		* LinkStructure(a_new). Only the nodes and keys that differ change: an edit's walk mostly keeps the chain below the edited node
		* (a detach's new chain is a prefix of the old), and a cell's detach walks thousands of geometries.
		*/
		void RelinkStructure(const void* a_geometry, const Structure& a_old, const Structure& a_new)
		{
			thread_local std::vector<const void*> t_old, t_new;
			StructureKeys(a_geometry, a_old, t_old);
			StructureKeys(a_geometry, a_new, t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_key) { Unlink(g_placementKeys, a_key, a_geometry); }, [&](const void* a_key) { g_placementKeys[a_key].insert(a_geometry); });
			t_old.assign(a_old.chain.begin(), a_old.chain.end());
			t_new.assign(a_new.chain.begin(), a_new.chain.end());
			std::ranges::sort(t_old);
			std::ranges::sort(t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_node) { Unlink(g_under, a_node, a_geometry); }, [&](const void* a_node) { g_under[a_node].insert(a_geometry); });
			SortNodesOf(a_old, t_old);
			SortNodesOf(a_new, t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_node) { Unlink(g_sorted, a_node, a_geometry); }, [&](const void* a_node) { g_sorted[a_node].push_back(a_geometry); });
		}

		// ---- The bound keys: the watched nodes each writer's publish key moves ----

		struct BoundNode
		{
			RE::NiPointer<RE::NiAVObject> node;  // held: a publish reads its bound
			std::vector<const void*> keys;
			const void* owner = nullptr;  // the nearest reference on its chain, its own included (a key)
			RE::FormType ownerType = RE::FormType::None;
			RE::FormID ownerID = 0;
			std::uint64_t kept = 0;
			bool world = false;  // seeded at an in-world attach and not detached since: kept from a prune
		};
		std::shared_mutex g_boundLock;
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_boundKeys;  // a writer's key -> the watched nodes it moves
		ankerl::unordered_dense::map<const void*, BoundNode> g_boundNodes;

		// ---- Objects that left the world: a kept item the sampling job's plans still name for a few frames after its detach ----

		// The objects in-world detaches took out in the last kLeftKeptNs, until an in-world attach brings them back. Kept for a time, not a
		// count: a coc unloads the whole exterior at once (about 100 000 objects), and the plans still name some of them after the load.
		// Bounded, so an address the engine reuses long after is not taken for one that left.
		constexpr std::uint64_t kLeftKeptNs = 60'000'000'000;
		constexpr std::size_t kLeftMost = 1u << 20;
		std::mutex g_leftLock;
		/** @brief An object as it left the world: its nearest reference then, which still names its owner (an actor's parts after a reset). */
		struct LeftObject
		{
			std::uint64_t time = 0;  // the detach
			const void* owner = nullptr;
			RE::FormType ownerType = RE::FormType::None;
			RE::FormID ownerID = 0;
		};
		ankerl::unordered_dense::map<const void*, LeftObject> g_left;
		std::deque<std::pair<std::uint64_t, const void*>> g_leftOrder;  // (detach time, object), oldest first
		std::atomic<std::uint64_t> g_leftReads{ 0 };

		void NoteLeft(const std::vector<std::pair<const void*, LeftObject>>& a_objects)
		{
			const auto now = NowNs();
			const std::scoped_lock lock(g_leftLock);
			for (auto [object, left] : a_objects) {
				left.time = now;
				g_left.insert_or_assign(object, left);
				g_leftOrder.emplace_back(now, object);
			}
			// An entry whose object came back, or left again later, no longer names its marker.
			while (!g_leftOrder.empty() && (g_leftOrder.size() > kLeftMost || now - g_leftOrder.front().first > kLeftKeptNs)) {
				const auto [time, object] = g_leftOrder.front();
				if (const auto it = g_left.find(object); it != g_left.end() && it->second.time == time)
					g_left.erase(it);
				g_leftOrder.pop_front();
			}
		}

		void NoteBack(const void* a_object)
		{
			const std::scoped_lock lock(g_leftLock);
			g_left.erase(a_object);
		}

		bool Left(const void* a_object, LeftObject* a_out = nullptr)
		{
			const std::scoped_lock lock(g_leftLock);
			const auto it = g_left.find(a_object);
			if (it == g_left.end())
				return false;
			if (a_out)
				*a_out = it->second;
			return true;
		}

		struct Counters
		{
			std::atomic<std::uint64_t> keptSets{ 0 }, entries{ 0 }, duplicates{ 0 }, keptNs{ 0 }, keptMaxNs{ 0 }, seeded{ 0 };
			std::atomic<std::uint64_t> seals{ 0 }, sealNs{ 0 }, sealMaxNs{ 0 }, sealComposed{ 0 }, installs{ 0 }, installNs{ 0 }, installMaxNs{ 0 }, installComposed{ 0 }, sealLightsNs{ 0 }, sealDirtyNs{ 0 };
			std::atomic<std::uint64_t> sealObserveNs{ 0 }, sealComposeNs{ 0 }, sealCopyNs{ 0 }, sealWaitNs{ 0 }, sealWaitMaxNs{ 0 }, sealInstalls{ 0 }, takeWaitNs{ 0 }, takeWaitMaxNs{ 0 };
			std::atomic<std::uint64_t> composerPasses{ 0 }, composerNs{ 0 }, composerMaxNs{ 0 }, composerComposed{ 0 }, composerInstalls{ 0 }, composerInstallNs{ 0 };
			std::atomic<std::uint64_t> tablesMade{ 0 }, changed{ 0 }, missing{ 0 }, pruned{ 0 };
			std::atomic<std::uint64_t> mainEntries{ 0 }, takes{ 0 }, takeNs{ 0 }, takeComposed{ 0 }, mainTables{ 0 }, mainChanged{ 0 };
			std::atomic<std::uint64_t> fadeNotes{ 0 }, fadeNotesOff{ 0 }, updates{ 0 }, boundPublishes{ 0 }, boundsRead{ 0 };
			std::atomic<std::uint64_t> edits{ 0 }, editWalks{ 0 }, editOrdinals{ 0 }, editNs{ 0 }, editMaxNs{ 0 }, watchedLate{ 0 };
			std::atomic<std::uint64_t> readRecord{ 0 }, readLive{ 0 };
			// Free and observe: records seeded at in-world attaches, subtrees leaving the world, rows composed at their sample from them.
			std::atomic<std::uint64_t> worldAttaches{ 0 }, worldGeometries{ 0 }, worldNs{ 0 }, worldMaxNs{ 0 }, worldLeaves{ 0 }, worldLeft{ 0 };
			std::atomic<std::uint64_t> placementReads{ 0 };
			// GateFactsOf answers: a geometry's own structure, or a node's from a geometry under it.
			std::atomic<std::uint64_t> gateGeometries{ 0 }, gateNodes{ 0 };
			// Seeds taken before the world update wrote their place, and reads that found one still Pending.
			std::atomic<std::uint64_t> seedsBeforeUpdate{ 0 }, placementPending{ 0 };
			std::atomic<std::uint64_t> composedNow{ 0 }, composedNowMissing{ 0 }, seedChecked{ 0 }, seedDiffer{ 0 }, setsFromRecords{ 0 }, keptUnseeded{ 0 };
			std::array<std::atomic<std::uint64_t>, 3> readLiveBy{};  // by ReadKind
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

		/** @brief a_property's values now, its shading inputs only with a_world (an in-world attach or swap, on the writer's thread). */
		PropertyValues ReadProperty(const RE::BSShaderProperty& a_property, bool a_world)
		{
			PropertyValues values;
			values.flags = a_property.flags.underlying();
			values.fadeNode = Engine::Lifetime::FadeNodeKeyOf(&a_property).Raw();
			if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
				values.lighting = true;
				if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material))
					values.materialAlpha = material->materialAlpha;
			}
			if (a_world)
				values.shading = ReadShadingInputs(a_property);
			return values;
		}

		/**
		* @brief The keys a writer publishes a_node's moves under: the node, every reference on its chain, or every node above it when there is
		* none, and its nearest ordered node. Mirrors FrameValues' KeysOf, the move keys WriterPublish's index uses.
		*/
		void KeysOf(const RE::NiAVObject& a_node, std::vector<const void*>& a_out, const void** a_owner = nullptr, RE::FormType* a_ownerType = nullptr,
			RE::FormID* a_ownerID = nullptr)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			a_out.clear();
			a_out.push_back(&a_node);
			bool reference = false;
			for (const RE::NiAVObject* at = &a_node; at; at = at->parent)
				if (const auto* owner = at->GetUserData()) {  // lifetime-ok: in the event that names the node
					if (!reference && a_owner) {
						*a_owner = owner;
						if (a_ownerType)
							*a_ownerType = owner->GetFormType();
						if (a_ownerID)
							*a_ownerID = owner->GetFormID();
					}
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
		* alive: in the sampling job's member, or on the thread of an event that names it. a_world: seeded at an in-world attach.
		*/
		void WatchNode(const RE::NiAVObject* a_node, std::uint64_t a_kept, bool a_world = false)
		{
			if (!a_node)
				return;
			auto& nodes = Nodes();
			const bool added = nodes.Watch(a_node, a_kept);
			if (a_world) {
				nodes.SetWorld(a_node, true);
				NoteBack(a_node);
			}
			{
				std::shared_lock lock(g_boundLock);
				if (const auto it = g_boundNodes.find(a_node); it != g_boundNodes.end() && it->second.kept >= a_kept && !added && (!a_world || it->second.world))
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
			const void* owner = nullptr;
			RE::FormType ownerType = RE::FormType::None;
			RE::FormID ownerID = 0;
			KeysOf(*a_node, keys, &owner, &ownerType, &ownerID);
			const std::unique_lock lock(g_boundLock);
			auto [it, fresh] = g_boundNodes.try_emplace(a_node);
			it->second.kept = (std::max)(it->second.kept, a_kept);
			it->second.world |= a_world;
			if (!fresh)
				return;
			it->second.node.reset(const_cast<RE::NiAVObject*>(a_node));
			it->second.keys = std::move(keys);
			it->second.owner = owner;
			it->second.ownerType = ownerType;
			it->second.ownerID = ownerID;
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
			const void* owner = nullptr;
			RE::FormType ownerType = RE::FormType::None;
			RE::FormID ownerID = 0;
			KeysOf(*a_node, keys, &owner, &ownerType, &ownerID);
			{
				const std::unique_lock lock(g_boundLock);
				const auto it = g_boundNodes.find(a_node);
				if (it == g_boundNodes.end())
					return;
				it->second.owner = owner;
				it->second.ownerType = ownerType;
				it->second.ownerID = ownerID;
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

		/**
		* @brief Watches a_property and its fade node. The property is read now. The node is read only through Lifetime::FadeNodeOf, which
		* gives it only while it is one of a_geometry's parents. Off the chain, a node already watched just takes the stamp. Otherwise it is
		* left unwatched: the entry then misses a record, and its row is made at its sample.
		*/
		void WatchProperty(const RE::BSShaderProperty* a_property, const RE::NiAVObject& a_geometry, std::uint64_t a_kept, bool a_world = false)
		{
			if (!a_property)
				return;
			auto& properties = Properties();
			properties.Watch(a_property, a_kept);
			if (a_world)
				properties.SetWorld(a_property, true);
			const auto seq = NextSeq();
			const auto values = ReadProperty(*a_property, a_world);
			properties.Write(a_property, seq, [&](PropertyValues& a_values) {
				a_values = values;
				return true;
			});
			if (!values.fadeNode)
				return;
			if (const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, a_property))
				WatchNode(fadeNode, a_kept, a_world);
			else if (Nodes().Watched(values.fadeNode))
				Nodes().Watch(values.fadeNode, a_kept);
		}

		void WatchAlpha(const RE::NiAlphaProperty* a_alpha, std::uint64_t a_kept, bool a_world = false)
		{
			if (!a_alpha)
				return;
			auto& alphas = Alphas();
			alphas.Watch(a_alpha, a_kept);
			if (a_world)
				alphas.SetWorld(a_alpha, true);
			const auto seq = NextSeq();
			const std::uint16_t flags = a_alpha->alphaFlags;
			alphas.Write(a_alpha, seq, [&](AlphaValues& a_values) {
				a_values.flags = flags;
				return true;
			});
		}

		/**
		* @brief a_node's part in the portal culls, if any, as the engine's OnVisible of its exact class acts: a room, a portal shared node, or
		* a multibound node with its cull mode and whether its shape is tested. On the editing thread.
		*/
		void NoteGate(const RE::NiAVObject& a_node, std::size_t a_at, std::vector<GateAt>& a_out)
		{
			static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
			static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
			static const std::uintptr_t multiBound = RE::VTABLE_BSMultiBoundNode[0].address();
			constexpr std::uint32_t kAlwaysDraw = 1u << 11;
			const auto at = static_cast<std::uint16_t>(a_at);
			if (Engine::VtableIs(&a_node, shared)) {
				a_out.push_back({ at, GateNode::Kind::Shared });
				return;
			}
			const bool isRoom = Engine::VtableIs(&a_node, room);
			if (!isRoom && !Engine::VtableIs(&a_node, multiBound))
				return;
			const auto& data = static_cast<const RE::BSMultiBoundNode&>(a_node).GetRuntimeData();
			a_out.push_back({ at, isRoom ? GateNode::Kind::Room : GateNode::Kind::MultiBound, static_cast<std::uint8_t>(data.cullingMode),
				!isRoom && data.multiBound && !(Engine::FlagsOf(&a_node) & kAlwaysDraw) });
		}

		/**
		* @brief a_geometry's chain: its parents, its nearest ordered node, the fade nodes and portal gates on it, and whether the main thread
		* writes it.
		*/
		void WalkChain(const RE::BSGeometry& a_geometry, Structure& a_out, const void* a_detaching = nullptr)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			a_out.chain.clear();
			a_out.gates.clear();
			a_out.fadeNodes.clear();
			a_out.owners.clear();
			a_out.ordered = nullptr;
			a_out.orderedIndex = kNotFound;
			a_out.ownerType = RE::FormType::None;
			a_out.ownerID = 0;
			a_out.mainOwned = false;
			// A detaching node ends the chain: what is above it is no longer the geometry's.
			if (&a_geometry == a_detaching)
				return;
			const auto own = [&](const RE::NiAVObject& a_object) {
				const auto* owner = Engine::Lifetime::ReferenceOf(a_object);
				if (!owner)
					return;
				if (a_out.owners.empty()) {
					a_out.ownerType = owner->GetFormType();
					a_out.ownerID = owner->GetFormID();
					const auto type = a_out.ownerType;
					a_out.mainOwned = owner == player || (type >= RE::FormType::ProjectileMissile && type <= RE::FormType::ProjectileBarrier);
				}
				a_out.owners.push_back(owner);
			};
			own(a_geometry);
			for (RE::NiAVObject* node = a_geometry.parent; node && a_out.chain.size() < Engine::kMaxParentDepth; node = node == a_detaching ? nullptr : node->parent) {
				a_out.chain.push_back(node);
				NoteGate(*node, a_out.chain.size() - 1, a_out.gates);
				if (!a_out.ordered && node->GetRTTI() == orderedRtti.get())
					a_out.ordered = node;
				if (node->AsFadeNode())
					a_out.fadeNodes.emplace_back(node, kNotFound);
				own(*node);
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

		/**
		* @brief Links a_walked (an edit's walks, made outside the lock) in place of the structures they replace, their kept version and
		* world mark carried, and applies the ordinals under the sort nodes.
		*/
		void LinkWalked(std::vector<Walked>& a_walked, const std::vector<std::pair<const void*, Ordinals>>& a_ordinals)
		{
			{
				const std::unique_lock lock(g_structureLock);
				for (auto& walked : a_walked) {
					auto [it, added] = g_structures.try_emplace(walked.geometry);
					if (added)
						LinkStructure(walked.geometry, walked.structure);
					else {
						RelinkStructure(walked.geometry, it->second, walked.structure);
						walked.structure.kept = it->second.kept;
						walked.structure.world |= it->second.world;
					}
					it->second = std::move(walked.structure);
					g_structureDirty.push_back(walked.geometry);
				}
				for (const auto& [node, ordinals] : a_ordinals)
					ApplyOrdinals(node, ordinals);
			}
			Wake();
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
		bool Compose(const void* a_geometry, const void* a_listedRoot, bool a_layer, const Structure* a_structure, OtherHalf& a_out, EntryKeys& a_keys)
		{
			a_keys = {};
			a_keys.keys[EntryKeys::kGeometry] = a_geometry;
			a_keys.keys[EntryKeys::kRoot] = a_listedRoot;
			std::memset(&a_out, 0, sizeof(a_out));
			GeometryValues geometry;
			if (!a_structure || !Geometries().Get(a_geometry, geometry))
				return false;
			a_keys.keys[EntryKeys::kProperty] = geometry.property;
			a_keys.keys[EntryKeys::kAlpha] = geometry.alpha;
			// The sun entry: the listed root's bound, or an unbounded sphere.
			NodeValues root;
			if (a_listedRoot) {
				if (!Nodes().Get(a_listedRoot, root))
					return false;
			}
			if (a_listedRoot && root.bound[3] >= 0.0f)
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
			if (a_layer && geometry.layer) {
				a_keys.keys[EntryKeys::kLayer] = geometry.layer;
				PropertyValues layer;
				if (!Properties().Get(geometry.layer, layer))
					return false;
				a_keys.keys[EntryKeys::kLayerFade] = layer.fadeNode;
				if (!FadeRow(&layer, a_out.layerFade))
					return false;
			} else if (a_layer) {
				a_out.layerFade[3] = -1.0f;
			}
			return true;
		}
		bool Compose(const Entry& a_entry, const Structure* a_structure, OtherHalf& a_out, EntryKeys& a_keys)
		{
			return Compose(a_entry.geometry.get(), a_entry.listedRoot.get(), a_entry.layer, a_structure, a_out, a_keys);
		}

		// ---- The composed state: the kept set, its values and the index from record keys to entries ----

		struct State
		{
			std::shared_ptr<const Kept> kept;
			std::vector<OtherHalf> values;  // by entry, as composed last
			std::vector<std::uint8_t> valid;
			std::vector<std::uint64_t> stamps;  // by entry: the stamp of the composition applied last
			// Kept across sets, updated by what a set adds and drops: each entry's record keys, and a record's key -> the entries that read it.
			ankerl::unordered_dense::map<EntryKey, EntryKeys, EntryKeyHash> keys;
			ankerl::unordered_dense::map<const void*, std::vector<EntryKey>> index;
			std::vector<std::uint32_t> mainEntries;
			std::shared_ptr<const SceneTable::MainValues> overlay;  // entries composed at takes that differ from the sealed values
			ankerl::unordered_dense::set<const void*> changed;  // move keys of entries whose value changed since the last seal (the composer's and the seal's)
			std::vector<const void*> requeue;  // keys the composer drained for a set that was replaced before it applied them
		};
		// The composer, the seal and the takes share the state under this lock. The composer composes outside it and applies under it.
		std::mutex g_stateLock;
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
		// The sampling job's last kept set: SeedKept adopts records for what it did not hold.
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

		/** @brief Entry a_entry of a_kept composed from the records. Any thread; g_structureLock held shared. */
		void ComposeEntry(const Kept& a_kept, std::uint32_t a_entry, Composed& a_out)
		{
			const auto& entry = a_kept.entries[a_entry];
			if (!entry.geometry) {
				a_out = {};
				return;
			}
			const auto it = g_structures.find(entry.geometry.get());
			a_out.valid = Compose(entry, it != g_structures.end() ? &it->second : nullptr, a_out.value, a_out.keys);
		}

		/** @brief a_entries of a_kept composed into a_out, in parallel when many. Any thread, no state lock. */
		void ComposeAll(const Kept& a_kept, const std::vector<std::uint32_t>& a_entries, std::vector<Composed>& a_out)
		{
			a_out.resize(a_entries.size());
			const std::shared_lock lock(g_structureLock);
			const auto run = [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t i = a_begin; i < a_end; ++i)
					ComposeEntry(a_kept, a_entries[i], a_out[i]);
			};
			if (a_entries.size() > 64)
				RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", a_entries.size(), 32, run);
			else
				run(0, a_entries.size());
		}

		/** @brief a_composed into the state. True when the entry's value or validity changed. g_stateLock held. */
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

		using KeySet = ankerl::unordered_dense::set<const void*>;

		void AddKeys(const Entry& a_entry, std::vector<const void*>& a_changed)
		{
			a_changed.push_back(a_entry.geometry.get());
			if (a_entry.listedRoot)
				a_changed.push_back(a_entry.listedRoot.get());
		}
		void AddKeys(const Entry& a_entry, KeySet& a_changed)
		{
			a_changed.insert(a_entry.geometry.get());
			if (a_entry.listedRoot)
				a_changed.insert(a_entry.listedRoot.get());
		}

		/**
		* @brief Compositions stamped a_stamp into the state. A composition started later read records at least as new, so an entry applied
		* with a newer stamp keeps it. The move keys of the entries whose value changed go to a_changed. g_stateLock held.
		*/
		template <class Keys>
		void ApplyAll(State& a_state, const std::vector<std::uint32_t>& a_entries, const std::vector<Composed>& a_composed, std::uint64_t a_stamp,
			Keys& a_changed)
		{
			for (std::size_t i = 0; i < a_entries.size(); ++i) {
				const auto entry = a_entries[i];
				if (a_state.stamps[entry] > a_stamp)
					continue;
				a_state.stamps[entry] = a_stamp;
				if (Apply(a_state, entry, a_composed[i]))
					AddKeys(a_state.kept->entries[entry], a_changed);
			}
		}

		/** @brief The entries of a_state's set that read the keys, sorted and once each. g_stateLock held. */
		void EntriesOf(const State& a_state, const std::vector<const void*>& a_keys, std::vector<std::uint32_t>& a_out)
		{
			for (const void* key : a_keys)
				if (const auto it = a_state.index.find(key); it != a_state.index.end())
					for (const auto& entry : it->second)
						if (const auto at = a_state.kept->at.find(entry); at != a_state.kept->at.end())
							a_out.push_back(at->second);
			std::ranges::sort(a_out);
			a_out.erase(std::ranges::unique(a_out).begin(), a_out.end());
		}

		// Stamps: one per composition, taken before it reads any record.
		std::atomic<std::uint64_t> g_stamp{ 0 };

		/** @brief The records nothing in a_index reads and no set newer than a_version watches go. Any thread, no state lock. */
		std::size_t Prune(std::uint64_t a_version, const ankerl::unordered_dense::set<const void*>& a_live)
		{
			std::size_t dropped = Nodes().Prune(a_version, a_live) + Properties().Prune(a_version, a_live) + Alphas().Prune(a_version, a_live) +
			                      Geometries().Prune(a_version, a_live);
			{
				const std::unique_lock lock(g_structureLock);
				for (auto it = g_structures.begin(); it != g_structures.end();)
					if (it->second.kept < a_version && !it->second.world && !a_live.contains(it->first)) {
						UnlinkStructure(it->first, it->second);
						DropPlacement(it->first);
						EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(it->second.geometry)));
						it = g_structures.erase(it);
						++dropped;
					} else
						++it;
			}
			const std::unique_lock lock(g_boundLock);
			for (auto it = g_boundNodes.begin(); it != g_boundNodes.end();)
				if (it->second.kept < a_version && !it->second.world && !a_live.contains(it->first)) {
					for (const void* key : it->second.keys)
						Unlink(g_boundKeys, key, it->first);
					EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(it->second.node)));
					it = g_boundNodes.erase(it);
					++dropped;
				} else
					++it;
			return dropped;
		}

		/**
		* @brief Installs a new kept set. Entries the last set held keep their values unless a_dirty names one of their records; the rest are
		* composed. On the composer (a_locked false) the composition runs outside the state lock and is dropped, its keys requeued, when
		* another set was installed meanwhile; at the seal (a_locked true, the lock held) it runs in place. The records nothing reads any more
		* go every few sets. False when the set was not installed.
		*/
		bool Install(std::shared_ptr<const Kept> a_kept, std::vector<const void*>& a_dirty, bool a_locked)
		{
			const auto start = NowNs();
			auto& state = MainState();
			std::unique_lock lock(g_stateLock, std::defer_lock);
			if (!a_locked)
				lock.lock();
			const std::size_t count = a_kept->entries.size();
			// The last set's entries whose records changed: composed again, not carried.
			ankerl::unordered_dense::set<EntryKey, EntryKeyHash> dirty;
			const auto previous = state.kept;
			a_dirty.insert(a_dirty.end(), state.requeue.begin(), state.requeue.end());
			state.requeue.clear();
			if (previous) {
				std::vector<std::uint32_t> touched;
				EntriesOf(state, a_dirty, touched);
				for (const auto i : touched) {
					const auto& entry = previous->entries[i];
					dirty.insert(EntryKey{ entry.geometry.get(), entry.listedRoot.get() });
				}
			}
			std::vector<std::uint32_t> compose;
			for (std::size_t i = 0; i < count; ++i) {
				const auto& entry = a_kept->entries[i];
				if (!entry.geometry)
					continue;
				const EntryKey key{ entry.geometry.get(), entry.listedRoot.get() };
				if (!previous || dirty.contains(key) || !previous->at.contains(key))
					compose.push_back(static_cast<std::uint32_t>(i));
			}
			const auto stamp = g_stamp.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (!a_locked)
				lock.unlock();
			std::vector<Composed> composed;
			ComposeAll(*a_kept, compose, composed);
			std::vector<std::uint32_t> mainEntries;
			{
				const std::shared_lock structures(g_structureLock);
				for (std::size_t i = 0; i < count; ++i)
					if (const auto& entry = a_kept->entries[i]; entry.geometry)
						if (const auto it = g_structures.find(entry.geometry.get()); it != g_structures.end() && it->second.mainOwned)
							mainEntries.push_back(static_cast<std::uint32_t>(i));
			}
			if (!a_locked)
				lock.lock();
			if (state.kept != previous) {
				// Another set went in meanwhile (the seal's): this one is older than what the slot holds, so it is dropped.
				state.requeue.insert(state.requeue.end(), a_dirty.begin(), a_dirty.end());
				return false;
			}
			State next;
			next.kept = std::move(a_kept);
			next.keys = std::move(state.keys);
			next.index = std::move(state.index);
			next.changed = std::move(state.changed);
			next.values.resize(count);
			next.valid.assign(count, 0);
			next.stamps.assign(count, 0);
			// Carried entries: their values as composed last (takes and the composer included).
			for (std::size_t i = 0; i < count; ++i) {
				const auto& entry = next.kept->entries[i];
				if (!entry.geometry || !previous)
					continue;
				if (const auto old = previous->at.find(EntryKey{ entry.geometry.get(), entry.listedRoot.get() }); old != previous->at.end()) {
					next.values[i] = state.values[old->second];
					next.valid[i] = state.valid[old->second];
					next.stamps[i] = state.stamps[old->second];
				}
			}
			// The last set's entries this one drops leave the index.
			if (previous)
				for (const auto& entry : previous->entries) {
					const EntryKey key{ entry.geometry.get(), entry.listedRoot.get() };
					if (next.kept->at.contains(key))
						continue;
					if (const auto it = next.keys.find(key); it != next.keys.end()) {
						IndexEntry(next, key, it->second, -1);
						next.keys.erase(it);
					}
				}
			// New and dirty entries: a set's values are as new as its own stamp, so an entry a take composed later keeps the take's.
			for (std::size_t c = 0; c < compose.size(); ++c) {
				const auto i = compose[c];
				if (next.stamps[i] > stamp)
					continue;
				next.stamps[i] = stamp;
				Apply(next, i, composed[c]);
				AddKeys(next.kept->entries[i], next.changed);
			}
			next.mainEntries = std::move(mainEntries);
			g_stats.installComposed.fetch_add(compose.size(), std::memory_order_relaxed);
			g_stats.mainEntries.store(next.mainEntries.size(), std::memory_order_relaxed);
			const auto version = next.kept->version;
			state = std::move(next);
			// The records no entry of this set reads and no newer set watches go, every few sets (a set mostly carries the last one's).
			static std::uint64_t installs = 0;
			ankerl::unordered_dense::set<const void*> live;
			if (++installs % 8 == 0) {
				live.reserve(state.index.size());
				for (const auto& [key, entries] : state.index)
					live.insert(key);
			}
			if (!a_locked)
				lock.unlock();
			if (!live.empty())
				g_stats.pruned.fetch_add(Prune(version, live), std::memory_order_relaxed);
			const auto ns = NowNs() - start;
			g_stats.installs.fetch_add(1, std::memory_order_relaxed);
			(a_locked ? g_stats.installNs : g_stats.composerInstallNs).fetch_add(ns, std::memory_order_relaxed);
			if (a_locked) {
				g_stats.sealInstalls.fetch_add(1, std::memory_order_relaxed);
				AddMax(g_stats.installMaxNs, ns);
			}
			return true;
		}

		// ---- The composer: composes the entries whose records changed, off the main thread ----

		// Set while the seal drains and composes: a composer pass that starts then leaves the drain to it.
		std::atomic<bool> g_sealing{ false };
		// Composer passes between their drain and their apply. The seal waits for them: the keys they drained are in no list.
		std::atomic<std::uint32_t> g_inFlight{ 0 };
		// A pass is queued; changed keys wait in the lists; a pass left its drain to the seal.
		std::atomic<bool> g_woken{ false }, g_dirtyPending{ false }, g_leftToSeal{ false };
		// The last pass's start. Writes within kPassGapNs of it wait for a later write, the next take or the seal, so a burst of writes
		// makes a few passes, not one per write.
		std::atomic<std::uint64_t> g_lastPassNs{ 0 };
		constexpr std::uint64_t kPassGapNs = 100'000;

		void ComposerPass();
		void SweepLights();
		void ComposeLights();

		org::async::SerializedTaskPump& ComposerLane()
		{
			// Never destroyed: writers may still wake it while the process tears down.
			static auto& lane = RenderGraph::Frame::MakeLane({ "CS.SimPub.Scene composer", RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
				[] { ComposerPass(); });
			return lane;
		}

		/** @brief A take, the seal or the delayed wake: a pass for the keys that wait, whatever the gap. */
		void WakeWaiting()
		{
			if (g_dirtyPending.load(std::memory_order_acquire) && !g_woken.exchange(true, std::memory_order_acq_rel))
				(void)ComposerLane().Notify();
		}

		// A wake is posted for the gap's end: the last writes of a burst are composed then, not at the seal.
		std::atomic<bool> g_delayedWake{ false };

		void Wake()
		{
			if (!g_dirtyPending.load(std::memory_order_relaxed))
				g_dirtyPending.store(true, std::memory_order_release);
			if (g_woken.load(std::memory_order_relaxed))
				return;
			const auto since = NowNs() - g_lastPassNs.load(std::memory_order_relaxed);
			if (since < kPassGapNs) {
				if (!g_delayedWake.exchange(true, std::memory_order_acq_rel))
					RenderGraph::Frame::DetachAfter(std::chrono::nanoseconds(kPassGapNs - since), RenderGraph::Frame::Executor::Preparation, "CS.SimPub.Scene wake", [] {
						g_delayedWake.store(false, std::memory_order_release);
						WakeWaiting();
					});
				return;
			}
			if (!g_woken.exchange(true, std::memory_order_acq_rel))
				(void)ComposerLane().Notify();
		}

		/** @brief Every record's dirty key a_drain names, sorted and once each (the structure's with the changed ones). */
		std::vector<const void*> TakeDirty(Drain a_drain)
		{
			std::vector<const void*> keys;
			Nodes().TakeDirty(keys, a_drain);
			if (a_drain != Drain::Fade) {
				Properties().TakeDirty(keys, a_drain);
				Alphas().TakeDirty(keys, a_drain);
				Geometries().TakeDirty(keys, a_drain);
				const std::unique_lock lock(g_structureLock);
				keys.insert(keys.end(), g_structureDirty.begin(), g_structureDirty.end());
				g_structureDirty.clear();
			}
			std::ranges::sort(keys);
			keys.erase(std::ranges::unique(keys).begin(), keys.end());
			return keys;
		}

		/**
		* @brief One composer pass, on a worker: a newer kept set is installed, then the entries whose records changed since the last drain are
		* composed outside the state lock and applied under it. The fade-dirty keys stay for the takes and the seal.
		*/
		void ComposerPass()
		{
			g_woken.store(false, std::memory_order_release);
			g_lastPassNs.store(NowNs(), std::memory_order_relaxed);
			g_dirtyPending.store(false, std::memory_order_release);
			g_inFlight.fetch_add(1, std::memory_order_seq_cst);
			if (g_sealing.load(std::memory_order_seq_cst)) {
				g_leftToSeal.store(true, std::memory_order_release);
				g_dirtyPending.store(true, std::memory_order_release);
				g_inFlight.fetch_sub(1, std::memory_order_seq_cst);
				return;
			}
			const auto start = NowNs();
			auto& state = MainState();
			auto keys = TakeDirty(Drain::Changed);
			std::shared_ptr<const Kept> kept = KeptSlot().load(std::memory_order_acquire);
			std::shared_ptr<const Kept> current;
			{
				const std::scoped_lock lock(g_stateLock);
				current = state.kept;
			}
			std::size_t composedCount = 0;
			if (kept && kept != current) {
				Install(std::move(kept), keys, false);
				g_stats.composerInstalls.fetch_add(1, std::memory_order_relaxed);
			} else if (current && !keys.empty()) {
				std::vector<std::uint32_t> entries;
				std::shared_ptr<const Kept> set;
				std::uint64_t stamp = 0;
				{
					const std::scoped_lock lock(g_stateLock);
					keys.insert(keys.end(), state.requeue.begin(), state.requeue.end());
					state.requeue.clear();
					EntriesOf(state, keys, entries);
					set = state.kept;
					stamp = g_stamp.fetch_add(1, std::memory_order_acq_rel) + 1;
				}
				std::vector<Composed> composed;
				ComposeAll(*set, entries, composed);
				const std::scoped_lock lock(g_stateLock);
				if (state.kept != set)
					state.requeue.insert(state.requeue.end(), keys.begin(), keys.end());
				else
					ApplyAll(state, entries, composed, stamp, state.changed);
				composedCount = entries.size();
			}
			static std::uint64_t passes = 0;
			if (++passes % 256 == 0)
				SweepLights();
			ComposeLights();
			g_inFlight.fetch_sub(1, std::memory_order_seq_cst);
			const auto ns = NowNs() - start;
			g_stats.composerPasses.fetch_add(1, std::memory_order_relaxed);
			g_stats.composerNs.fetch_add(ns, std::memory_order_relaxed);
			g_stats.composerComposed.fetch_add(composedCount, std::memory_order_relaxed);
			AddMax(g_stats.composerMaxNs, ns);
		}

		// ---- Lights: the shadow scene node's lights, kept from SWF's light queue calls and the writers' events ----

		struct LightStats
		{
			std::atomic<std::uint64_t> sealed{ 0 }, tables{ 0 }, tracked{ 0 }, forgotten{ 0 }, swept{ 0 }, refreshed{ 0 }, rekeyed{ 0 }, hidden{ 0 };
			std::atomic<std::uint64_t> readRecord{ 0 }, readMain{ 0 }, readNoRecord{ 0 };
		} g_lights;

		/** @brief Whether a_object's nearest reference is the player or a projectile, which the main thread writes between seals. */
		bool MainOwned(const RE::NiAVObject* a_object)
		{
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (const auto* owner = Engine::Lifetime::ReferenceOf(*a_object)) {
					const auto type = owner->GetFormType();
					return owner == player || (type >= RE::FormType::ProjectileMissile && type <= RE::FormType::ProjectileBarrier);
				}
			return false;
		}

		/** @brief a_niLight's values now. On the writer's thread, right after its write, or on a thread that holds the light. */
		LightRecord RecordOf(const RE::NiLight& a_niLight)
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
			record.hidden = a_niLight.GetFlags().any(RE::NiAVObject::Flag::kHidden);
			return record;
		}

		/** @brief A tracked light. Its BSLight is held, which holds the NiLight without changing the NiLight's count (the engine's purge reads that). */
		struct LightState
		{
			RE::NiPointer<RE::BSLight> light;
			LightRecord values{};
			std::vector<const void*> keys;   // the keys its writers publish it under (KeysOf its NiLight), in g_boundKeys tagged
			std::vector<const void*> chain;  // its NiLight's parents: an attach of one of them keys it again
			const void* cell = nullptr;      // its reference's cell: that cell's job writes weather-driven colours inline
		};
		// Lock order: g_boundLock before g_lightLock.
		std::mutex g_lightLock;
		ankerl::unordered_dense::map<const void*, LightState> g_lightStates;                  // by BSLight
		std::atomic<std::uint64_t> g_lightReadTracked{ 0 };                                    // free: lights read from their tracked record (not in the step)
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_lightUnder;     // node -> BSLights with it on their NiLight's chain
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_lightsByNi;     // NiLight -> its BSLights
		std::atomic<bool> g_lightsChanged{ false };
		// Lights queued since the queues were last applied: their makers may write them after the queue call (Light Placer's bulbs).
		std::vector<const void*> g_lightsFresh;
		// The newest lights table the composer made; the seal makes one itself when a light changed since.
		std::atomic<std::shared_ptr<const SceneTable::Lights>>& LightTable()
		{
			static auto* table = new std::atomic<std::shared_ptr<const SceneTable::Lights>>();
			return *table;
		}

		// A light's entry in g_boundKeys: its BSLight with the low bit set, so PublishBounds tells it from a node.
		const void* Tagged(const void* a_light) { return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(a_light) | 1); }
		bool IsTagged(const void* a_entry) { return (reinterpret_cast<std::uintptr_t>(a_entry) & 1) != 0; }
		const void* Untagged(const void* a_entry) { return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(a_entry) & ~std::uintptr_t(1)); }

		void ChangedLight()
		{
			g_lightsChanged.store(true, std::memory_order_release);
			Wake();
		}

		/** @brief a_state's keys and chain out of the indexes. g_boundLock (unique) and g_lightLock held. */
		void UnindexLight(const void* a_light, const LightState& a_state)
		{
			for (const void* key : a_state.keys)
				Unlink(g_boundKeys, key, Tagged(a_light));
			for (const void* node : a_state.chain)
				Unlink(g_lightUnder, node, a_light);
		}

		/** @brief a_state's keys and chain made from its NiLight now, and indexed. g_boundLock (unique) and g_lightLock held. */
		void IndexLight(const void* a_light, LightState& a_state)
		{
			const auto* niLight = a_state.light->light.get();
			KeysOf(*niLight, a_state.keys);
			a_state.chain.clear();
			for (const RE::NiAVObject* at = niLight->parent; at && a_state.chain.size() < Engine::kMaxParentDepth; at = at->parent)
				a_state.chain.push_back(at);
			for (const void* key : a_state.keys)
				g_boundKeys[key].push_back(Tagged(a_light));
			for (const void* node : a_state.chain)
				g_lightUnder[node].push_back(a_light);
			const auto* owner = Engine::Lifetime::ReferenceOf(*niLight);
			a_state.cell = owner ? owner->GetParentCell() : nullptr;
		}

		/** @brief SWF_HOOK_ADD_LIGHT and SWF_HOOK_ADD_BSLIGHT's POST: a light queued for the main scene's lists, read on the calling thread. */
		void TrackLight(RE::BSLight* a_light)
		{
			const auto* niLight = a_light ? a_light->light.get() : nullptr;
			if (!niLight)
				return;
			const bool mainOwned = MainOwned(niLight);
			auto values = RecordOf(*niLight);
			values.mainOwned = mainOwned;
			{
				const std::unique_lock bounds(g_boundLock);
				const std::scoped_lock lock(g_lightLock);
				auto [it, added] = g_lightStates.try_emplace(a_light);
				if (!added)
					UnindexLight(a_light, it->second);
				else {
					it->second.light.reset(a_light);
					g_lightsByNi[niLight].push_back(a_light);
				}
				it->second.values = values;
				IndexLight(a_light, it->second);
				g_lightsFresh.push_back(a_light);
			}
			g_lights.tracked.fetch_add(1, std::memory_order_relaxed);
			ChangedLight();
		}

		/** @brief a_light leaves the table: its references go to the engine lane. g_boundLock (unique) and g_lightLock held. */
		void DropLight(ankerl::unordered_dense::map<const void*, LightState>::iterator a_it)
		{
			const void* light = a_it->first;
			UnindexLight(light, a_it->second);
			if (const auto* niLight = a_it->second.light ? a_it->second.light->light.get() : nullptr)
				Unlink(g_lightsByNi, niLight, light);
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(a_it->second.light)));
			g_lightStates.erase(a_it);
		}

		/** @brief SWF_HOOK_REMOVE_LIGHT's POST: the light was queued for removal. */
		void ForgetLight(const void* a_light)
		{
			{
				const std::unique_lock bounds(g_boundLock);
				const std::scoped_lock lock(g_lightLock);
				const auto it = g_lightStates.find(a_light);
				if (it == g_lightStates.end())
					return;
				DropLight(it);
			}
			g_lights.forgotten.fetch_add(1, std::memory_order_relaxed);
			ChangedLight();
		}

		/** @brief A writer moved one of a_light's keys: its values are read now, on the writer's thread. g_lightLock not held. */
		void RefreshLight(const void* a_light)
		{
			bool changed = false;
			{
				const std::scoped_lock lock(g_lightLock);
				const auto it = g_lightStates.find(a_light);
				if (it == g_lightStates.end() || !it->second.light || !it->second.light->light)
					return;
				auto values = RecordOf(*it->second.light->light);
				values.mainOwned = it->second.values.mainOwned;
				if (std::memcmp(&values, &it->second.values, sizeof(values)) != 0) {
					it->second.values = values;
					changed = true;
				}
			}
			g_lights.refreshed.fetch_add(1, std::memory_order_relaxed);
			if (changed)
				ChangedLight();
		}

		/** @brief a_node was attached: the lights under it are keyed again and read (their reference may have changed). */
		void RekeyLightsUnder(const void* a_node)
		{
			{
				const std::scoped_lock lock(g_lightLock);
				if (!g_lightUnder.contains(a_node))
					return;
			}
			{
				const std::unique_lock bounds(g_boundLock);
				const std::scoped_lock lock(g_lightLock);
				const auto under = g_lightUnder.find(a_node);
				if (under == g_lightUnder.end())
					return;
				const auto lights = under->second;
				for (const void* light : lights) {
					auto& state = g_lightStates.find(light)->second;
					UnindexLight(light, state);
					IndexLight(light, state);
					const auto* niLight = state.light->light.get();
					state.values = RecordOf(*niLight);
					state.values.mainOwned = MainOwned(niLight);
					g_lights.rekeyed.fetch_add(1, std::memory_order_relaxed);
				}
			}
			ChangedLight();
		}

		/** @brief A scene update's hidden bit on a node: a light's NiLight takes it. */
		void NoteLightHidden(const void* a_node, bool a_hidden)
		{
			bool changed = false;
			{
				const std::scoped_lock lock(g_lightLock);
				const auto it = g_lightsByNi.find(a_node);
				if (it == g_lightsByNi.end())
					return;
				for (const void* light : it->second)
					if (auto state = g_lightStates.find(light); state != g_lightStates.end() && state->second.values.hidden != a_hidden) {
						state->second.values.hidden = a_hidden;
						changed = true;
					}
			}
			g_lights.hidden.fetch_add(1, std::memory_order_relaxed);
			if (changed)
				ChangedLight();
		}

		/**
		* @brief The composer, every few passes: lights the engine let go of without a removal call (its purge drops a light whose NiLight
		* only the BSLight holds) are dropped when nothing but this table holds the BSLight. Reads only the counts of objects it holds.
		*/
		void SweepLights()
		{
			std::size_t swept = 0;
			{
				const std::unique_lock bounds(g_boundLock);
				const std::scoped_lock lock(g_lightLock);
				std::vector<const void*> gone;
				for (const auto& [key, state] : g_lightStates) {
					const auto* light = state.light.get();
					const auto* niLight = light ? light->light.get() : nullptr;
					if (!light || (light->GetRefCount() == 1 && (!niLight || niLight->GetRefCount() == 1)))
						gone.push_back(key);
				}
				for (const void* key : gone)
					DropLight(g_lightStates.find(key));
				swept = gone.size();
			}
			if (swept) {
				g_lights.swept.fetch_add(swept, std::memory_order_relaxed);
				ChangedLight();
			}
		}

		/** @brief The lights table from the tracked lights. Any thread. */
		std::shared_ptr<const SceneTable::Lights> MakeLightTable()
		{
			auto lights = std::make_shared<SceneTable::Lights>();
			const std::scoped_lock lock(g_lightLock);
			lights->reserve(g_lightStates.size());
			for (const auto& [light, state] : g_lightStates)
				lights->emplace(light, state.values);
			g_lights.sealed.store(lights->size(), std::memory_order_relaxed);
			g_lights.tables.fetch_add(1, std::memory_order_relaxed);
			return lights;
		}

		/** @brief The composer: a new lights table when one changed. */
		void ComposeLights()
		{
			if (g_lightsChanged.exchange(false, std::memory_order_acq_rel))
				LightTable().store(MakeLightTable(), std::memory_order_release);
		}

		/** @brief The seal: the composer's lights table, or a new one when a light changed after it (no engine reads). */
		std::shared_ptr<const SceneTable::Lights> SealLights()
		{
			if (g_lightsChanged.exchange(false, std::memory_order_acq_rel))
				LightTable().store(MakeLightTable(), std::memory_order_release);
			auto table = LightTable().load(std::memory_order_acquire);
			return table ? table : std::make_shared<const SceneTable::Lights>();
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

		/**
		* @brief At a seal: the composer's work is finished here. The seal waits for a composer pass between its drain and its apply, then
		* composes what changed since the composer's last drain (a new kept set the composer has not installed: every new entry) and copies
		* the values into the step's table. Main thread, no engine reads.
		*/
		std::shared_ptr<const void> Seal()
		{
			auto& current = Current();
			auto& state = MainState();
			const auto start = NowNs();
			if (Simulation::Publication::Observes(Family::Scene))
				ObserveBounds();
			const auto observed = NowNs();
			g_sealing.store(true, std::memory_order_seq_cst);
			while (g_inFlight.load(std::memory_order_seq_cst))
				_mm_pause();
			const auto waited = NowNs();
			auto lights = SealLights();
			const auto lit = NowNs();
			auto kept = KeptSlot().load(std::memory_order_acquire);
			g_dirtyPending.store(false, std::memory_order_release);
			auto dirty = TakeDirty(Drain::All);
			const auto drained = NowNs();
			g_stats.sealObserveNs.fetch_add(observed - start, std::memory_order_relaxed);
			g_stats.sealWaitNs.fetch_add(waited - observed, std::memory_order_relaxed);
			AddMax(g_stats.sealWaitMaxNs, waited - observed);
			g_stats.sealLightsNs.fetch_add(lit - waited, std::memory_order_relaxed);
			g_stats.sealDirtyNs.fetch_add(drained - lit, std::memory_order_relaxed);
			const auto* previous = current.get();
			std::unique_lock lock(g_stateLock);
			if (kept && kept != state.kept) {
				Install(std::move(kept), dirty, true);
			} else if (state.kept) {
				dirty.insert(dirty.end(), state.requeue.begin(), state.requeue.end());
				state.requeue.clear();
				std::vector<std::uint32_t> entries;
				EntriesOf(state, dirty, entries);
				const auto stamp = g_stamp.fetch_add(1, std::memory_order_acq_rel) + 1;
				std::vector<Composed> composed;
				ComposeAll(*state.kept, entries, composed);
				ApplyAll(state, entries, composed, stamp, state.changed);
				g_stats.sealComposed.fetch_add(entries.size(), std::memory_order_relaxed);
			}
			const auto composedNs = NowNs();
			auto changed = std::make_shared<std::vector<const void*>>(std::move(state.changed).extract());
			state.changed.clear();
			std::shared_ptr<std::vector<OtherHalf>> values;
			const bool sameSet = previous && previous->kept == state.kept;
			const bool same = sameSet && changed->empty() && !previous->mainValues && previous->lights == lights;
			if (!same && state.kept) {
				// Entries with no record are left out: their rows read live.
				values = std::make_shared<std::vector<OtherHalf>>(state.values);
				for (std::size_t i = 0; i < state.valid.size(); ++i)
					if (!state.valid[i])
						(*values)[i].half[3] = std::numeric_limits<float>::quiet_NaN();
			}
			const auto keptNow = state.kept;
			if (!same)
				state.overlay = nullptr;
			lock.unlock();
			g_stats.sealComposeNs.fetch_add(composedNs - drained, std::memory_order_relaxed);
			g_stats.sealCopyNs.fetch_add(NowNs() - composedNs, std::memory_order_relaxed);
			g_sealing.store(false, std::memory_order_seq_cst);
			g_leftToSeal.store(false, std::memory_order_relaxed);
			WakeWaiting();
			const auto ns = NowNs() - start;
			g_stats.seals.fetch_add(1, std::memory_order_relaxed);
			g_stats.sealNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.sealMaxNs, ns);
			if (same)
				return current;
			auto table = std::make_shared<SceneTable>();
			table->lights = std::move(lights);
			table->kept = keptNow;
			table->values = std::move(values);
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
			WakeWaiting();
			const auto dirty = TakeDirty(Drain::Fade);
			const auto start = NowNs();
			const std::scoped_lock lock(g_stateLock);
			const auto locked = NowNs();
			g_stats.takeWaitNs.fetch_add(locked - start, std::memory_order_relaxed);
			AddMax(g_stats.takeWaitMaxNs, locked - start);
			if (!current || !current->values || current->kept != state.kept || !state.kept) {
				// No table of this set yet (the composer installed a set the seal has not published): the fade keys wait for the seal.
				state.requeue.insert(state.requeue.end(), dirty.begin(), dirty.end());
				return current;
			}
			std::vector<std::uint32_t> entries;
			EntriesOf(state, dirty, entries);
			entries.insert(entries.end(), state.mainEntries.begin(), state.mainEntries.end());
			std::ranges::sort(entries);
			entries.erase(std::ranges::unique(entries).begin(), entries.end());
			const auto stamp = g_stamp.fetch_add(1, std::memory_order_acq_rel) + 1;
			std::vector<Composed> composed;
			ComposeAll(*state.kept, entries, composed);
			std::vector<const void*> applied;
			ApplyAll(state, entries, composed, stamp, applied);
			g_stats.takeComposed.fetch_add(entries.size(), std::memory_order_relaxed);
			g_stats.takes.fetch_add(1, std::memory_order_relaxed);
			// Compared with the current table, not the state: the composer may have applied a value since the seal, which only this
			// table's overlay carries to the readers before the next seal.
			std::vector<const void*> changed;
			std::shared_ptr<SceneTable::MainValues> overlay;
			for (const auto i : entries) {
				OtherHalf value = state.values[i];
				if (!state.valid[i])
					value.half[3] = std::numeric_limits<float>::quiet_NaN();
				const OtherHalf* shown = &(*current->values)[i];
				if (current->mainValues)
					if (const auto it = current->mainValues->find(i); it != current->mainValues->end())
						shown = &it->second;
				if (std::memcmp(shown, &value, sizeof(value)) == 0)
					continue;
				AddKeys(state.kept->entries[i], changed);
				if (!overlay)
					overlay = state.overlay ? std::make_shared<SceneTable::MainValues>(*state.overlay) : std::make_shared<SceneTable::MainValues>();
				if (std::memcmp(&(*current->values)[i], &value, sizeof(value)) != 0)
					overlay->insert_or_assign(i, value);
				else
					overlay->erase(i);
			}
			if (changed.empty()) {
				g_stats.takeNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
				return current;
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
			kLightHidden,
			kLightFields
		};
		constexpr std::array<const char*, kLightFields> kLightFieldNames{ "position", "radius", "fade", "diffuse", "hidden" };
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
		Simulation::Publication::RegisterFamily(Family::Scene, { .take = &Take, .beforeSeal = nullptr, .stats = &Stats });
		logger::info("[SimPub] scene: the placement rows' other half (sun entry, fade node, forward sort) of FrameValues' kept geometries, kept from DCLF's "
					 "scene events and the writers' publishes, composed at the seal");
	}

	namespace
	{
		/**
		* @brief a_kept's new entries take the records their attach seeded, with no engine read. Each record is stamped with the set, so a
		* detach leaves it to a prune. An entry with a record missing (attached before the publication ran, or its listed root not found at
		* the attach) takes none: its composition fails, so its row is read live at its sample, and the index's geometry key composes it
		* again when an attach seeds it later. Returns the entries adopted; a_missing counts the rest.
		*/
		std::uint32_t AdoptSeeded(const Kept& a_kept, const Kept* a_previous, std::uint32_t& a_missing)
		{
			const auto version = a_kept.version;
			a_missing = 0;
			std::vector<const Entry*> fresh;
			for (const auto& entry : a_kept.entries) {
				if (!entry.geometry || (a_previous && a_previous->at.contains(EntryKey{ entry.geometry.get(), entry.listedRoot.get() })))
					continue;
				GeometryValues values;
				if (!Geometries().Get(entry.geometry.get(), values) || (entry.listedRoot && !Nodes().Watched(entry.listedRoot.get())) ||
					(values.property && !Properties().Watched(values.property)) || (values.alpha && !Alphas().Watched(values.alpha))) {
					++a_missing;
					continue;
				}
				fresh.push_back(&entry);
			}
			{
				const std::shared_lock lock(g_structureLock);
				const auto before = fresh.size();
				std::erase_if(fresh, [](const Entry* a_entry) { return !g_structures.contains(a_entry->geometry.get()); });
				a_missing += static_cast<std::uint32_t>(before - fresh.size());
			}
			// Only the new entries are stamped: the carried ones were by an earlier set, and an installed set's index keeps them from a prune.
			for (const auto* at : fresh) {
				const auto& entry = *at;
				GeometryValues values;
				Geometries().Watch(entry.geometry.get(), version);
				if (Geometries().Get(entry.geometry.get(), values)) {
					if (values.property)
						Properties().Watch(values.property, version);
					if (values.layer)
						Properties().Watch(values.layer, version);
					if (values.alpha)
						Alphas().Watch(values.alpha, version);
					PropertyValues property;
					if (values.property && Properties().Get(values.property, property) && property.fadeNode)
						Nodes().Watch(property.fadeNode, version);
				}
				if (entry.listedRoot)
					Nodes().Watch(entry.listedRoot.get(), version);
			}
			{
				const std::unique_lock lock(g_structureLock);
				for (const auto* entry : fresh)
					if (const auto it = g_structures.find(entry->geometry.get()); it != g_structures.end())
						it->second.kept = (std::max)(it->second.kept, version);
			}
			const std::unique_lock lock(g_boundLock);
			for (const auto* entry : fresh)
				if (const auto it = entry->listedRoot ? g_boundNodes.find(entry->listedRoot.get()) : g_boundNodes.end(); it != g_boundNodes.end())
					it->second.kept = (std::max)(it->second.kept, version);
			return static_cast<std::uint32_t>(fresh.size());
		}
	}

	void SeedKept(Kept& a_kept)
	{
		if (!Publishing())
			return;
		// Nothing holds the engine's writers while this job runs, so it reads no engine: the new entries take the records seeded at their
		// attaches, and nothing seeds the rest later.
		std::uint32_t missing = 0;
		a_kept.seeded = AdoptSeeded(a_kept, SeededSet().get(), missing);
		g_stats.keptUnseeded.fetch_add(missing, std::memory_order_relaxed);
		if (!missing)
			g_stats.setsFromRecords.fetch_add(1, std::memory_order_relaxed);
	}

	std::string ExplainCompose(const void* a_geometry, const void* a_listedRoot)
	{
		std::string out;
		{
			const std::shared_lock lock(g_structureLock);
			const auto it = g_structures.find(a_geometry);
			out += it == g_structures.end() ? "no structure" : fmt::format("structure (world {}, kept {})", it->second.world, it->second.kept);
		}
		GeometryValues geometry;
		if (!Geometries().Get(a_geometry, geometry))
			return out + ", no geometry record (watched " + (Geometries().Watched(a_geometry) ? "yes" : "no") + ")";
		NodeValues root;
		if (a_listedRoot && !Nodes().Get(a_listedRoot, root))
			out += fmt::format(", no listed root record {:p}", a_listedRoot);
		PropertyValues property;
		if (geometry.property && !Properties().Get(geometry.property, property))
			out += ", no property record";
		else if (geometry.property && property.fadeNode && !Nodes().Get(property.fadeNode, root))  // lifetime-ok: CS's record, a key
			out += fmt::format(", no fade node record {:p}", property.fadeNode);                     // lifetime-ok: CS's record, printed
		AlphaValues alpha;
		if (geometry.alpha && !Alphas().Get(geometry.alpha, alpha))
			out += ", no alpha record";
		return out;
	}

	bool ComposeNow(const RE::BSGeometry& a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out)
	{
		if (!SeedsAtAttach())
			return false;
		EntryKeys keys;
		bool composed = false;
		{
			const std::shared_lock lock(g_structureLock);
			const auto it = g_structures.find(&a_geometry);
			composed = it != g_structures.end() && Compose(&a_geometry, a_listedRoot, a_layer, &it->second, a_out, keys);
		}
		(composed ? g_stats.composedNow : g_stats.composedNowMissing).fetch_add(1, std::memory_order_relaxed);
		return composed;
	}

	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out)
	{
		if (!a_object || !Publishing())
			return ChainState::Unknown;
		{
			const std::shared_lock lock(g_structureLock);
			if (const auto it = g_structures.find(a_object); it != g_structures.end()) {
				const auto& structure = it->second;
				a_out.owner = structure.owners.empty() ? nullptr : structure.owners.front();
				a_out.ownerType = structure.ownerType;
				a_out.ownerID = structure.ownerID;
				StructureKeys(a_object, structure, a_out.keys);
				return ChainState::Known;
			}
		}
		{
			const std::shared_lock lock(g_boundLock);
			if (const auto it = g_boundNodes.find(a_object); it != g_boundNodes.end()) {
				a_out.owner = it->second.owner;
				a_out.ownerType = it->second.ownerType;
				a_out.ownerID = it->second.ownerID;
				a_out.keys = it->second.keys;
				return ChainState::Known;
			}
		}
		LeftObject left;
		if (!Left(a_object, &left))
			return ChainState::Unknown;
		// Out of the world: it keeps the owner it left with, and answers to itself and that owner.
		g_leftReads.fetch_add(1, std::memory_order_relaxed);
		a_out.owner = left.owner;
		a_out.ownerType = left.ownerType;
		a_out.ownerID = left.ownerID;
		a_out.keys.assign(1, a_object);
		if (left.owner)
			a_out.keys.push_back(left.owner);
		return ChainState::OutOfWorld;
	}

	void PublishPlacementsUnder(const void* a_node)
	{
		if (!a_node || !Publishing())
			return;
		const Engine::LiveReads::HookScope hook;
		const std::shared_lock structures(g_structureLock);
		const auto take = [&](const void* a_geometry) {
			if (const auto at = g_structures.find(a_geometry); at != g_structures.end() && at->second.world && at->second.geometry)
				TakePlacement(*at->second.geometry, false, CarriesPalette(at->second));
		};
		take(a_node);
		if (const auto it = g_under.find(a_node); it != g_under.end())
			for (const void* geometry : it->second)
				take(geometry);
	}

	void SetPlacementSampler(PlacementSampler a_sample)
	{
		g_placementSampler.store(a_sample, std::memory_order_release);
	}

	ChainState PlacementOf(const void* a_geometry, Placement& a_out)
	{
		if (!a_geometry || !Publishing())
			return ChainState::Unknown;
		{
			auto& shard = PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_geometry); it != shard.map.end()) {
				auto& entry = it->second;
				// Seeded before the world update: its transform is the one it was loaded with (identity at the origin) or an earlier
				// place, so nothing is drawn from it.
				if (!entry.worldUpdated) {
					g_stats.placementPending.fetch_add(1, std::memory_order_relaxed);
					return ChainState::Pending;
				}
				a_out = entry.values;
				if (entry.read) {
					// No writer moved it since the last read: the engine's next update copied world into its previous world.
					a_out.moving = false;
					if (a_out.previousTransform)
						std::memcpy(a_out.transform + 12, a_out.transform, 12 * sizeof(float));
				}
				entry.read = true;
				g_stats.placementReads.fetch_add(1, std::memory_order_relaxed);
				return ChainState::Known;
			}
		}
		if (!Left(a_geometry))
			return ChainState::Unknown;
		g_leftReads.fetch_add(1, std::memory_order_relaxed);
		return ChainState::OutOfWorld;
	}

	ChainState PaletteOf(const void* a_geometry, std::shared_ptr<const std::vector<std::array<float, 4>>>& a_out)
	{
		a_out.reset();
		if (!a_geometry || !Publishing())
			return ChainState::Unknown;
		{
			auto& shard = PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_geometry); it != shard.map.end()) {
				// Its bones were read before the world update too.
				if (!it->second.worldUpdated)
					return ChainState::Pending;
				a_out = it->second.values.palette;
				return ChainState::Known;
			}
		}
		return Left(a_geometry) ? ChainState::OutOfWorld : ChainState::Unknown;
	}

	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under)
	{
		a_under = false;
		if (!a_geometry || !Publishing())
			return ChainState::Unknown;
		{
			const std::shared_lock lock(g_structureLock);
			if (const auto it = g_structures.find(a_geometry); it != g_structures.end()) {
				a_under = a_geometry == a_node || std::ranges::find(it->second.chain, a_node) != it->second.chain.end();
				return ChainState::Known;
			}
		}
		if (!Left(a_geometry))
			return ChainState::Unknown;
		g_leftReads.fetch_add(1, std::memory_order_relaxed);
		return ChainState::OutOfWorld;
	}

	ChainState GateFactsOf(const void* a_object, GateFacts& a_out)
	{
		a_out.chain.clear();
		a_out.gates.clear();
		if (!a_object || !Publishing())
			return ChainState::Unknown;
		{
			// a_structure's chain from a_from on, with a_object at a_from (a geometry's own chain starts above it).
			const auto take = [&](const Structure& a_structure, std::size_t a_from) {
				a_out.chain.insert(a_out.chain.end(), a_structure.chain.begin() + static_cast<std::ptrdiff_t>(a_from), a_structure.chain.end());
				for (const auto& gate : a_structure.gates)
					if (gate.at >= a_from)
						a_out.gates.push_back({ a_structure.chain[gate.at], gate.kind, gate.cullingMode, gate.shape });
			};
			const std::shared_lock lock(g_structureLock);
			if (const auto it = g_structures.find(a_object); it != g_structures.end()) {
				a_out.chain.push_back(a_object);
				take(it->second, 0);
				g_stats.gateGeometries.fetch_add(1, std::memory_order_relaxed);
				return ChainState::Known;
			}
			// A node: the watched geometries under it share its chain above it, since an edit above it walks them all again.
			if (const auto under = g_under.find(a_object); under != g_under.end())
				for (const void* geometry : under->second)
					if (const auto it = g_structures.find(geometry); it != g_structures.end())
						if (const auto at = std::ranges::find(it->second.chain, a_object); at != it->second.chain.end()) {
							take(it->second, static_cast<std::size_t>(at - it->second.chain.begin()));
							g_stats.gateNodes.fetch_add(1, std::memory_order_relaxed);
							return ChainState::Known;
						}
		}
		if (!Left(a_object))
			return ChainState::Unknown;
		g_leftReads.fetch_add(1, std::memory_order_relaxed);
		a_out.chain.assign(1, a_object);
		return ChainState::OutOfWorld;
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
		Wake();
	}

	const SceneTable* Read(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Reads(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	const SceneTable* Observed(const Simulation::Publication::Step* a_step)
	{
		return a_step && Simulation::Publication::Observes(Family::Scene) ? a_step->Table<SceneTable>() : nullptr;
	}

	void NoteRead(bool a_record, ReadKind a_kind) noexcept
	{
		(a_record ? g_stats.readRecord : g_stats.readLive).fetch_add(1, std::memory_order_relaxed);
		if (!a_record)
			g_stats.readLiveBy[static_cast<std::size_t>(a_kind)].fetch_add(1, std::memory_order_relaxed);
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
			if (flags)
				NoteLightHidden(node->key, (node->flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden)) != 0);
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
			// The fade node is not read here. A property write reports whatever node the property names, and that one may be freed.
			// OnPropertiesSetFadeNode watches a node the engine sets. Otherwise the entry misses a record, and its row is made at its sample.
			Properties().Write(property->key, seq, [&](PropertyValues& a_values) {
				const auto before = a_values;
				if (fields & PropertyField::kFlags)
					a_values.flags = property->flags;
				if (fields & PropertyField::kFadeNode)
					a_values.fadeNode = property->fadeNode;
				if (fields & (PropertyField::kMaterial | PropertyField::kMaterialAlpha))
					a_values.materialAlpha = property->materialAlpha;
				return std::memcmp(&before, &a_values, sizeof(before)) != 0;
			});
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
			GeometryValues swappedOut;
			const bool watched = Geometries().Write(geometry->key, seq, [&](GeometryValues& a_values) {
				const GeometryValues before = a_values;
				swappedOut = before;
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
			// A swapped-in property or alpha is watched from now, read on the writer's thread where the geometry holds it, and is the world's
			// while the geometry is.
			const bool world = Geometries().IsWorld(geometry->key);
			const auto watch = [&](const void* a_key, bool a_alpha) {
				if (!a_key)
					return;
				if (a_alpha ? Alphas().Watched(a_key) : Properties().Watched(a_key))
					return;
				g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
				if (a_alpha)
					WatchAlpha(static_cast<const RE::NiAlphaProperty*>(a_key), 0, world);
				else
					WatchProperty(static_cast<const RE::BSShaderProperty*>(a_key), *static_cast<const RE::NiAVObject*>(geometry->key), 0, world);
			};
			watch(geometry->property, false);
			watch(layer, false);
			watch(geometry->alpha, true);
			// An in-world geometry's swap moves its use from the old property or alpha to the new one.
			if (world) {
				const auto move = [&](auto& a_records, const void* a_old, const void* a_new) {
					if (a_old == a_new)
						return;
					a_records.AddUser(a_new);
					if (a_records.RemoveUser(a_old))
						a_records.DropUnkept(a_old);
				};
				if (fields & GeometryField::kProperty)
					move(Properties(), swappedOut.property, geometry->property);
				if (fields & GeometryField::kLayer)
					move(Properties(), swappedOut.layer, layer);
				if (fields & GeometryField::kAlpha)
					move(Alphas(), swappedOut.alpha, geometry->alpha);
			}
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
			EngineReleases::Release(RE::NiPointer<RE::NiRefObject>(std::move(*held)));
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

	namespace
	{
		bool MainScene(const void* a_node)
		{
			const auto* state = globals::game::smState;
			return a_node && state && state->shadowSceneNode[0] == a_node;
		}

		/**
		* @brief SWF_HOOK_PROPERTIES_SET_FADE_NODE's POST: the fade node of every shader property under the object was set (an arrow that sticks
		* in an actor takes the actor's). The watched properties take theirs now, on the writing thread; a new fade node is watched from here.
		*/
		void OnPropertiesSetFadeNode(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* object = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
			if (!object)
				return;
			std::vector<RE::NiAVObject*> stack{ object };
			while (!stack.empty()) {
				auto* at = stack.back();
				stack.pop_back();
				if (auto* geometry = at->AsGeometry()) {
					const auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
					if (!property)
						continue;
					const void* fadeNode = Engine::Lifetime::FadeNodeKeyOf(property).Raw();
					const auto seq = NextSeq();
					const bool watched = Properties().Write(property, seq, [&](PropertyValues& a_values) {
						const bool changed = a_values.fadeNode != fadeNode;
						a_values.fadeNode = fadeNode;
						return changed;
					});
					// A geometry the engine skipped keeps its old fade node, which may be freed: only a node on its chain is read.
					if (watched && fadeNode && !Nodes().Watched(fadeNode))
						if (const auto* live = Engine::Lifetime::FadeNodeOf(*geometry, property)) {
							g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
							WatchNode(live, 0, Properties().IsWorld(property));
						}
				} else if (auto* node = at->AsNode(); node && stack.size() < 4096)
					for (const auto& child : Engine::Children(*node))
						if (child)
							stack.push_back(child.get());
			}
		}

		/**
		* @brief SWF_HOOK_PROCESS_QUEUED_LIGHTS' POST: the queues were applied, once a drawn frame. The lights queued since are read again
		* here, on the thread that applied them, after their makers' writes.
		*/
		void OnProcessQueuedLights(const SWF_EventHeader*, std::uintptr_t*, void*)
		{
			std::vector<const void*> fresh;
			{
				const std::scoped_lock lock(g_lightLock);
				fresh.swap(g_lightsFresh);
			}
			for (const void* light : fresh)
				RefreshLight(light);
		}

		/** @brief SWF_HOOK_CELL_LIGHT_COLORS' POST, on the cell job's thread: the cell's lights whose colour follows the weather were written. */
		void OnCellLightColors(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const void* cell = SceneWriter::Arg<void*>(a_event, 0);
			std::vector<const void*> lights;
			{
				const std::scoped_lock lock(g_lightLock);
				for (const auto& [light, state] : g_lightStates)
					if (state.cell == cell)
						lights.push_back(light);
			}
			for (const void* light : lights)
				RefreshLight(light);
		}

		/**
		* @brief SWF_HOOK_REFERENCE_DISABLE and SWF_HOOK_REFERENCE_ENABLE's POST: a scripted fade out or in stored its 3D's LOD type (+0x153)
		* inline. The fade node's values are read now, on the calling thread.
		*/
		void OnReferenceFade(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* reference = SceneWriter::Arg<RE::TESObjectREFR*>(a_event, 0);
			auto* root = reference ? reference->Get3D() : nullptr;
			if (auto* fade = root ? root->AsFadeNode() : nullptr)
				NoteFade(fade);
		}

		/** @brief ShadowSceneNode::AddLight (NiLight, params) returned the light it queued. */
		void OnAddLight(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (!MainScene(SceneWriter::Arg<void*>(a_event, 0)))
				return;
			TrackLight(reinterpret_cast<RE::BSLight*>(reinterpret_cast<const SWF_CallEvent*>(a_event)->result));
		}

		/** @brief ShadowSceneNode::AddLight (BSLight) queued an existing light. */
		void OnAddBSLight(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (MainScene(SceneWriter::Arg<void*>(a_event, 0)))
				TrackLight(SceneWriter::Arg<RE::BSLight*>(a_event, 1));
		}

		/** @brief ShadowSceneNode::RemoveLight (BSLight): PRE notes whether the node takes removals now (allowLightRemoveQueues), POST forgets the light. */
		void OnRemoveLight(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* node = SceneWriter::Arg<std::byte*>(a_event, 0);
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = MainScene(node) && *reinterpret_cast<const std::uint8_t*>(node + 0x300) != 0;
				return;
			}
			const auto* light = SceneWriter::Arg<const RE::NiPointer<RE::BSLight>*>(a_event, 1);
			if (a_scratch[0] && light && light->get())
				ForgetLight(light->get());
		}
	}

	void SubscribeWriters()
	{
		if (!Publishing())
			return;
		const auto* api = SceneWriter::Api();
		if (!api || api->abiMinor < 8 || !SceneWriter::SubscribeCall(SWF_HOOK_PARTICLES_JOB, &OnParticlesJob, SWF_PHASE_PRE | SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_UPDATE_CELL_NODE, &OnUpdateCellNode, SWF_PHASE_PRE | SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_ADD_LIGHT, &OnAddLight, SWF_PHASE_POST) || !SceneWriter::SubscribeCall(SWF_HOOK_ADD_BSLIGHT, &OnAddBSLight, SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_REMOVE_LIGHT, &OnRemoveLight, SWF_PHASE_PRE | SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_PROPERTIES_SET_FADE_NODE, &OnPropertiesSetFadeNode, SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_PROCESS_QUEUED_LIGHTS, &OnProcessQueuedLights, SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_CELL_LIGHT_COLORS, &OnCellLightColors, SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_REFERENCE_DISABLE, &OnReferenceFade, SWF_PHASE_POST) ||
			!SceneWriter::SubscribeCall(SWF_HOOK_REFERENCE_ENABLE, &OnReferenceFade, SWF_PHASE_POST))
			::RenderGraph::Fatal("simulation snapshot",
				"the scene family needs SceneWriterFramework's particles job, root update and light queue calls (ABI minor 8)");
	}

	void NoteLightWritten(const void* a_niLight)
	{
		if (!a_niLight || !Publishing())
			return;
		std::vector<const void*> lights;
		{
			const std::scoped_lock lock(g_lightLock);
			if (const auto it = g_lightsByNi.find(a_niLight); it != g_lightsByNi.end())
				lights = it->second;
		}
		for (const void* light : lights)
			RefreshLight(light);
	}

	namespace
	{
		// Sky's colours, which external emittance may point at (FUN_141480fc0). Sky::SetColor writes them in place. A few fixed addresses.
		std::shared_mutex g_skyColourLock;
		ankerl::unordered_dense::map<const void*, std::array<float, 3>> g_skyColours;
	}

	void PublishShading(const RE::BSShaderProperty* a_property)
	{
		if (!a_property || !Publishing())
			return;
		const Engine::LiveReads::HookScope hook;
		Properties().TouchWorld(a_property, [&](PropertyValues& a_values) { a_values.shading = ReadShadingInputs(*a_property); });
	}

	ChainState BoundOf(const void* a_node, float (&a_out)[4])
	{
		if (!a_node || !Publishing())
			return ChainState::Unknown;
		NodeValues values;
		if (Nodes().Get(a_node, values) && values.bound[3] >= 0.0f) {
			std::copy(std::begin(values.bound), std::end(values.bound), a_out);
			return ChainState::Known;
		}
		return Left(a_node) ? ChainState::OutOfWorld : ChainState::Unknown;
	}

	void PublishSkyColour(const RE::NiColor* a_colour)
	{
		if (!a_colour)
			return;
		const std::unique_lock lock(g_skyColourLock);
		g_skyColours[a_colour] = { a_colour->red, a_colour->green, a_colour->blue };
	}

	ChainState ShadingOf(const void* a_property, const void* a_geometry, LightingShadingInputs& a_out)
	{
		if (!a_property || !Publishing())
			return ChainState::Unknown;
		PropertyValues values;
		if (!Properties().Get(a_property, values) || !values.shading.read)
			return a_geometry && Left(a_geometry) ? ChainState::OutOfWorld : ChainState::Unknown;
		a_out = values.shading;
		if (a_out.emissiveKey) {
			const std::shared_lock lock(g_skyColourLock);
			if (const auto it = g_skyColours.find(a_out.emissiveKey); it != g_skyColours.end())
				std::copy(it->second.begin(), it->second.end(), a_out.emissive);
		}
		return ChainState::Known;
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
		// A write hook: its reads are on the writer's thread.
		const Engine::LiveReads::HookScope hook;
		{
			const std::shared_lock structures(g_structureLock);
			if (const auto it = g_placementKeys.find(a_key); it != g_placementKeys.end())
				for (const void* geometry : it->second)
					if (const auto at = g_structures.find(geometry); at != g_structures.end() && at->second.world && at->second.geometry)
						TakePlacement(*at->second.geometry, false, CarriesPalette(at->second));
		}
		std::shared_lock lock(g_boundLock);
		const auto it = g_boundKeys.find(a_key);
		if (it == g_boundKeys.end())
			return;
		g_stats.boundPublishes.fetch_add(1, std::memory_order_relaxed);
		g_stats.boundsRead.fetch_add(it->second.size(), std::memory_order_relaxed);
		for (const void* node : it->second) {
			if (IsTagged(node)) {
				RefreshLight(Untagged(node));
				continue;
			}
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
	}

	namespace
	{
		/**
		* @brief The node FrameValues lists a_geometry under (its sun entry): a reference's topmost node, none for an actor, or with no reference
		* the nearest BSMultiBoundNode. Mirrors Coordinator::MirrorSunEntry.
		*/
		const RE::NiAVObject* ListedRootOf(const RE::BSGeometry& a_geometry)
		{
			static const REL::Relocation<const RE::NiRTTI*> multiBound{ RE::BSMultiBoundNode::Ni_RTTI };
			if (const auto* reference = a_geometry.GetUserData()) {
				if (reference->GetFormType() == RE::FormType::ActorCharacter)
					return nullptr;
				const RE::NiAVObject* root = &a_geometry;
				for (const RE::NiAVObject* node = a_geometry.parent; node && node->GetUserData() == reference; node = node->parent)
					root = node;
				return root;
			}
			for (const RE::NiAVObject* node = a_geometry.parent; node; node = node->parent)
				if (const_cast<RE::NiAVObject*>(node)->GetRTTI() == multiBound.get())
					return node;
			return nullptr;
		}

		/** @brief Whether a_world is a_parent's world times a_local, up to the float error of the engine's multiply. */
		bool ComposedWorld(const RE::NiTransform& a_parent, const RE::NiTransform& a_local, const RE::NiTransform& a_world)
		{
			const RE::NiTransform composed = a_parent * a_local;
			// Far looser than the multiply's rounding, far tighter than the gap to a stale world.
			constexpr float kRotate = 1e-3f;
			if (std::abs(composed.scale - a_world.scale) > kRotate * (std::max)(1.0f, std::abs(composed.scale)))
				return false;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					if (std::abs(composed.rotate.entry[i][j] - a_world.rotate.entry[i][j]) > kRotate)
						return false;
			const float t[3]{ composed.translate.x - a_world.translate.x, composed.translate.y - a_world.translate.y, composed.translate.z - a_world.translate.z };
			const float reach = (std::max)({ std::abs(composed.translate.x), std::abs(composed.translate.y), std::abs(composed.translate.z) });
			const float limit = 0.05f + 1e-5f * reach;
			return std::abs(t[0]) <= limit && std::abs(t[1]) <= limit && std::abs(t[2]) <= limit;
		}

		/**
		* @brief Whether the engine's world update has written a_object's place: its world is its parent's world times its local at every
		* node from it up to a_top, the attached root, whose parent is in the world. A subtree attached before its update still holds the
		* worlds it was loaded with (identity at the origin) or an earlier place. A billboard node turns its world to the camera, so its
		* own world is not compared. a_memo holds the answers of one attach by node. In the attach hook.
		*/
		bool WorldUpdated(const RE::NiAVObject& a_object, const RE::NiAVObject& a_top, ankerl::unordered_dense::map<const RE::NiAVObject*, bool>& a_memo)
		{
			static const REL::Relocation<const RE::NiRTTI*> billboard{ RE::NiBillboardNode::Ni_RTTI };
			if (const auto it = a_memo.find(&a_object); it != a_memo.end())
				return it->second;
			bool updated = true;
			if (const auto* parent = a_object.parent) {
				if (const_cast<RE::NiAVObject&>(a_object).GetRTTI() != billboard.get())
					updated = ComposedWorld(parent->world, a_object.local, a_object.world);
				if (updated && &a_object != &a_top)
					updated = WorldUpdated(*parent, a_top, a_memo);
			}
			a_memo.insert_or_assign(&a_object, updated);
			return updated;
		}

		/**
		* @brief An in-world attach, on the attaching thread right after the engine's attach: every geometry under a_root gets its records
		* (geometry, properties, alpha, fade node, listed root) and its structure, read now, marked as the world's. The records then follow the
		* writers' events like a kept set's, so a geometry kept later composes from them with no engine read.
		*/
		void SeedAttached(const RE::NiAVObject& a_root)
		{
			const auto start = NowNs();
			std::vector<RE::BSGeometry*> geometries;
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				if (auto* geometry = a_object.AsGeometry())
					geometries.push_back(geometry);
			});
			if (geometries.empty())
				return;
			auto& records = Geometries();
			std::vector<Walked> walked;
			walked.reserve(geometries.size());
			std::vector<const void*> sortNodes;
			for (auto* geometry : geometries) {
				NoteBack(geometry);
				const auto& data = geometry->GetGeometryRuntimeData();
				const auto* property = data.shaderProperty.get();
				const auto* alpha = data.alphaProperty.get();
				const auto* layer = LayerPropertyOf(*geometry);
				records.Watch(geometry, 0);
				const bool wasWorld = records.IsWorld(geometry);
				records.SetWorld(geometry, true);
				const auto seq = NextSeq();
				records.Write(geometry, seq, [&](GeometryValues& a_values) {
					a_values = { property, alpha, layer };
					return true;
				});
				WatchProperty(property, *geometry, 0, true);
				WatchProperty(layer, *geometry, 0, true);
				WatchAlpha(alpha, 0, true);
				// Properties and alphas are shared between geometries (a model's copies): each stays the world's while one in-world geometry uses it.
				if (!wasWorld) {
					Properties().AddUser(property);
					Properties().AddUser(layer);
					Alphas().AddUser(alpha);
				}
				WatchNode(ListedRootOf(*geometry), 0, true);
				auto& at = walked.emplace_back();
				at.geometry = geometry;
				at.structure.geometry.reset(geometry);
				WalkChain(*geometry, at.structure);
				at.structure.world = true;
				if (at.structure.ordered) {
					WatchNode(static_cast<const RE::NiAVObject*>(at.structure.ordered), 0, true);
					sortNodes.push_back(at.structure.ordered);
				}
				for (const auto& [node, index] : at.structure.fadeNodes)
					sortNodes.push_back(node);
			}
			std::ranges::sort(sortNodes);
			sortNodes.erase(std::ranges::unique(sortNodes).begin(), sortNodes.end());
			std::vector<std::pair<const void*, Ordinals>> ordinals(sortNodes.size());
			for (std::size_t i = 0; i < sortNodes.size(); ++i) {
				ordinals[i].first = sortNodes[i];
				OrdinalsUnder(*static_cast<const RE::NiNode*>(sortNodes[i]), nullptr, ordinals[i].second);
			}
			// A kept geometry's structure is replaced by the same walk, its kept version carried.
			{
				const std::unique_lock lock(g_structureLock);
				for (auto& at : walked) {
					auto [it, added] = g_structures.try_emplace(at.geometry);
					if (!added) {
						UnlinkStructure(at.geometry, it->second);
						at.structure.kept = it->second.kept;
					}
					it->second = std::move(at.structure);
					LinkStructure(at.geometry, it->second);
					g_structureDirty.push_back(at.geometry);
				}
				for (const auto& [node, nodeOrdinals] : ordinals)
					ApplyOrdinals(node, nodeOrdinals);
			}
			{
				// The attach is a write hook: the geometries' transform halves are taken now, and their writers' publishes take them again.
				// A geometry the world update has not placed yet is Pending until the update's hook (NiAVObject::Update's POST,
				// PublishPlacementsUnder) or a writer's publish takes it again.
				const Engine::LiveReads::HookScope hook;
				const std::shared_lock structures(g_structureLock);
				ankerl::unordered_dense::map<const RE::NiAVObject*, bool> updated;
				for (const auto* geometry : geometries) {
					const auto at = g_structures.find(geometry);
					const bool worldUpdated = WorldUpdated(*geometry, a_root, updated);
					if (!worldUpdated)
						g_stats.seedsBeforeUpdate.fetch_add(1, std::memory_order_relaxed);
					TakePlacement(*geometry, true, at != g_structures.end() && CarriesPalette(at->second), worldUpdated);
				}
			}
			Wake();
			const auto ns = NowNs() - start;
			g_stats.worldAttaches.fetch_add(1, std::memory_order_relaxed);
			g_stats.worldGeometries.fetch_add(geometries.size(), std::memory_order_relaxed);
			g_stats.worldNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.worldMaxNs, ns);
		}

		/**
		* @brief An in-world detach, before the engine's: the subtree's records stop being the world's. Those no kept set watched go now, with
		* their engine references; the rest go at a prune once no kept set reads them.
		*/
		void LeaveWorld(const RE::NiAVObject& a_root)
		{
			std::vector<const void*> geometries, nodes;
			// Each object's nearest reference as it leaves, top down: a depth-first walk visits a node's parent last at the depth above it.
			std::vector<std::pair<const void*, LeftObject>> left;
			std::vector<const RE::TESObjectREFR*> ownerAt;
			const RE::TESObjectREFR* above = nullptr;
			for (const RE::NiAVObject* at = a_root.parent; at && !above; at = at->parent)
				above = Engine::Lifetime::ReferenceAtHook(*at);
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t a_depth) {
				(a_object.AsGeometry() ? geometries : nodes).push_back(&a_object);
				const auto* owner = Engine::Lifetime::ReferenceAtHook(a_object);
				if (!owner)
					owner = a_depth ? ownerAt[a_depth - 1] : above;
				ownerAt.resize(a_depth + 1);
				ownerAt[a_depth] = owner;
				left.push_back({ &a_object, { 0, owner, owner ? owner->GetFormType() : RE::FormType::None, owner ? owner->GetFormID() : 0 } });
			});
			NoteLeft(left);
			for (const void* geometry : geometries)
				DropPlacement(geometry);
			for (const void* geometry : geometries) {
				GeometryValues values;
				// A shared property or alpha goes only when no in-world geometry uses it any more.
				if (Geometries().Leave(geometry, values)) {
					for (const void* key : { values.property, values.layer })
						if (Properties().RemoveUser(key))
							Properties().DropUnkept(key);
					if (Alphas().RemoveUser(values.alpha))
						Alphas().DropUnkept(values.alpha);
				}
			}
			std::vector<RE::NiPointer<RE::NiRefObject>> released;
			{
				const std::unique_lock lock(g_boundLock);
				for (const void* node : nodes) {
					Nodes().SetWorld(node, false);
					const auto it = g_boundNodes.find(node);
					if (it == g_boundNodes.end())
						continue;
					it->second.world = false;
					if (it->second.kept || !Nodes().DropUnkept(node))
						continue;
					for (const void* key : it->second.keys)
						Unlink(g_boundKeys, key, node);
					released.emplace_back(std::move(it->second.node));
					g_boundNodes.erase(it);
				}
			}
			{
				const std::unique_lock lock(g_structureLock);
				for (const void* geometry : geometries) {
					const auto it = g_structures.find(geometry);
					if (it == g_structures.end())
						continue;
					it->second.world = false;
					if (it->second.kept)
						continue;
					UnlinkStructure(geometry, it->second);
					released.emplace_back(std::move(it->second.geometry));
					g_structures.erase(it);
				}
			}
			for (auto& reference : released)
				EngineReleases::Push(std::move(reference));
			g_stats.worldLeaves.fetch_add(1, std::memory_order_relaxed);
			g_stats.worldLeft.fetch_add(geometries.size(), std::memory_order_relaxed);
		}

		/** @brief The edit's structure work for the watched geometries it moves. See NoteStructure. */
		void Restructure(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_attached)
		{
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
			LinkWalked(walked, ordinals);
			const auto ns = NowNs() - start;
			g_stats.editNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.editMaxNs, ns);
		}
	}

	void NoteStructure(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_attached, bool a_inWorld)
	{
		if (!a_child || !Publishing())
			return;
		// A watched node attached elsewhere (an arrow stuck in an actor) answers to its new parent's references: keyed again, read now.
		if (a_attached) {
			RekeyNode(a_child);
			RekeyLightsUnder(a_child);
		}
		const bool seeds = SeedsAtAttach();
		// BSParticleSystemManager's AttachChild sets no parent, so a master particle system it takes looks out of the world at its attach.
		// It is drawn as the world's, and its detach from the manager is seen in the world (LeaveWorld), so its attach seeds like one.
		static const REL::Relocation<const RE::NiRTTI*> managerRtti{ RE::BSParticleSystemManager::Ni_RTTI };
		if (a_attached && !a_inWorld && a_parent && const_cast<RE::NiAVObject*>(a_parent)->GetRTTI() == managerRtti.get())
			a_inWorld = true;
		// A subtree leaving the world: its records may go at the next prune unless a kept set reads them. A child in a portal graph's
		// always-render list stays in the world without a parent: the engine draws it from the list.
		if (seeds && !a_attached && a_inWorld && !AlwaysRender::Listed(a_child))
			LeaveWorld(*a_child);
		// Out of the world too: a reference's 3D leaves the world whole, then its subtree is taken apart outside it.
		Restructure(a_child, a_parent, a_attached);
		// A subtree entering the world: its records are seeded here, on the attaching thread, so a geometry's first sample reads no engine.
		if (seeds && a_attached && a_inWorld)
			SeedAttached(*a_child);
		// The primary cull noted this edit's structure before the walks above changed the gates the portal judge reads (GateFactsOf). Noted
		// again now, so a judge that read the old gates in between judges again.
		if (const auto* input = a_parent ? Extensions::MainCullInput() : nullptr; input && input->contribution.structure)
			input->contribution.structure(a_parent);
	}

	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed)
	{
		// A root with a parent joins and leaves the world by its child edits: a cell's category nodes, which the list also holds, or a
		// reference whose detach from its room is still queued (NoteStructure keeps it in the world at that detach).
		if (!SeedsAtAttach() || a_root.parent)  // lifetime-ok: in the list writer's event, which holds the root
			return;
		if (!a_listed) {
			LeaveWorld(a_root);
			return;
		}
		// Its detach from the room noted every object under it as gone from the world.
		std::vector<const void*> objects;
		Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) { objects.push_back(&a_object); });
		{
			const std::scoped_lock lock(g_leftLock);
			for (const void* object : objects)
				g_left.erase(object);
		}
		SeedAttached(a_root);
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
		// A row the step has no entry for is checked against what its attach's records compose (free's first samples).
		OtherHalf seeded;
		const bool seedCheck = !record;
		if (!record) {
			g_stats.noRecord[site][pass].fetch_add(1, std::memory_order_relaxed);
			if (!ComposeNow(a_geometry, a_listedRoot, a_layerFade != nullptr, seeded))
				return;
			g_stats.seedChecked.fetch_add(1, std::memory_order_relaxed);
			record = &seeded;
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
		if (seedCheck)
			g_stats.seedDiffer.fetch_add(1, std::memory_order_relaxed);
		else {
			g_stats.mismatched[site][pass].fetch_add(1, std::memory_order_relaxed);
			for (std::size_t f = 0; f < kFields; ++f)
				if (differs[f])
					g_fields[f][pass].fetch_add(1, std::memory_order_relaxed);
		}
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
		if (const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property)) {
			const auto* node = reinterpret_cast<const std::byte*>(fadeNode);
			NodeValues kept;
			const bool watched = Nodes().Get(fadeNode, kept);
			logger::info("[SimPub] scene observe: fade node {} of '{}': currentFade {:.3f} (record {}), LOD +0x153 {:02X} (record {:02X}), bound centre ({:.2f} {:.2f} {:.2f})",
				fmt::ptr(fadeNode), NameOf(&a_geometry), *reinterpret_cast<const float*>(node + 0x130), watched ? fmt::format("{:.3f}", kept.currentFade) : std::string("none"),
				*reinterpret_cast<const std::uint8_t*>(node + 0x153), kept.lodType, kept.bound[0], kept.bound[1], kept.bound[2]);
		}
		logger::info("[SimPub] scene observe: {}{} '{}' under '{}' ({}) differs from the step in {} ({} pass): live sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} "
					 "{:.3f} {:.2f}) sort ({:.3f} {:.3f} {:.3f} {:08X}); record sun ({:.3f} {:.3f} {:.3f} {:.3f}) fade ({:.3f} {:.3f} {:.3f} {:.2f}) sort ({:.3f} "
					 "{:.3f} {:.3f} {:08X})",
			seedCheck ? "attach-seeded " : "", a_site == Site::Item ? "item" : "root dependent", NameOf(&a_geometry), NameOf(static_cast<const RE::NiAVObject*>(a_listedRoot)), OwnerOf(&a_geometry), fields,
			a_mainOnly ? "main-only" : "lane", a_half[0], a_half[1], a_half[2], a_half[3], a_half[4], a_half[5], a_half[6], a_half[7], a_half[8], a_half[9],
			a_half[10], std::bit_cast<std::uint32_t>(a_half[11]), record->half[0], record->half[1], record->half[2], record->half[3], record->half[4],
			record->half[5], record->half[6], record->half[7], record->half[8], record->half[9], record->half[10], std::bit_cast<std::uint32_t>(record->half[11]));
	}

	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out)
	{
		const auto step = Simulation::Publication::Newest();
		const auto* table = step ? step->Table<SceneTable>() : nullptr;
		const auto* lights = table ? table->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneTable::Lights::const_iterator{};
		if (!lights || it == lights->end()) {
			// Free: a light queued after the seal takes the newest values its events left (the tracked record), not the engine's.
			if (Simulation::Publication::Free()) {
				const std::scoped_lock lock(g_lightLock);
				if (const auto state = g_lightStates.find(&a_light); state != g_lightStates.end() && !state->second.values.mainOwned) {
					a_out = state->second.values;
					g_lightReadTracked.fetch_add(1, std::memory_order_relaxed);
					return true;
				}
			}
			g_lights.readNoRecord.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (it->second.mainOwned) {
			g_lights.readMain.fetch_add(1, std::memory_order_relaxed);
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
		auto live = RecordOf(*niLight);
		live.mainOwned = record.mainOwned;
		std::array<bool, kLightFields> differs{};
		differs[kLightPosition] = Differs(live.position, record.position, 3);
		differs[kLightRadius] = live.radius != record.radius;
		differs[kLightFade] = live.fade != record.fade;
		differs[kLightDiffuse] = Differs(live.diffuse, record.diffuse, 3);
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
		logger::info("[SimPub] scene observe: light '{}' ({} {}) differs from the step in {}: live pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} hidden {}; "
					 "record pos ({:.2f} {:.2f} {:.2f}) radius {:.2f} fade {:.3f} hidden {}",
			NameOf(niLight), kLightOwnerNames[owner], OwnerOf(niLight), fields, live.position[0], live.position[1], live.position[2], live.radius, live.fade,
			live.hidden, record.position[0], record.position[1], record.position[2], record.radius, record.fade, record.hidden);
	}

	std::string Stats()
	{
		const auto load = [](const std::atomic<std::uint64_t>& a_value) { return a_value.load(std::memory_order_relaxed); };
		const auto mean = [](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? a_ns / 1000.0 / a_count : 0.0; };
		const auto seals = load(g_stats.seals), keptSets = load(g_stats.keptSets), installs = load(g_stats.installs), takes = load(g_stats.takes);
		const auto sealInstalls = load(g_stats.sealInstalls), composerInstalls = load(g_stats.composerInstalls), passes = load(g_stats.composerPasses);
		std::string out = fmt::format("{} kept sets handed over ({:.1f} us mean, {:.1f} us max to make and adopt records; {} geometries in the last, {} kept twice, {} entries from their attach's records, {} with a record missing (read live)), "
									  "{} seals ({:.1f} us mean, {:.1f} us max on the main thread: {:.1f} us observing, {:.1f} us waiting for the composer ({:.1f} us max), {:.1f} us the lights, {:.1f} us the dirty keys, {:.1f} us composing, {:.1f} us the table; "
									  "{} entries composed there), {} kept sets installed ({} at the seal, {:.1f} us mean, {:.1f} us max; {} by the composer, {:.1f} us mean; {} entries composed), "
									  "composer: {} passes ({:.1f} us mean, {:.1f} us max), {} entries composed; {} tables made, {} keys changed, "
									  "{} compositions missing a record, {} records pruned",
			keptSets, mean(load(g_stats.keptNs), keptSets), load(g_stats.keptMaxNs) / 1000.0, load(g_stats.entries), load(g_stats.duplicates), load(g_stats.seeded), load(g_stats.keptUnseeded), seals,
			mean(load(g_stats.sealNs), seals), load(g_stats.sealMaxNs) / 1000.0, mean(load(g_stats.sealObserveNs), seals), mean(load(g_stats.sealWaitNs), seals),
			load(g_stats.sealWaitMaxNs) / 1000.0, mean(load(g_stats.sealLightsNs), seals), mean(load(g_stats.sealDirtyNs), seals), mean(load(g_stats.sealComposeNs), seals), mean(load(g_stats.sealCopyNs), seals),
			load(g_stats.sealComposed), installs, sealInstalls,
			mean(load(g_stats.installNs), sealInstalls), load(g_stats.installMaxNs) / 1000.0, composerInstalls, mean(load(g_stats.composerInstallNs), composerInstalls),
			load(g_stats.installComposed), passes, mean(load(g_stats.composerNs), passes),
			load(g_stats.composerMaxNs) / 1000.0, load(g_stats.composerComposed), load(g_stats.tablesMade), load(g_stats.changed), load(g_stats.missing),
			load(g_stats.pruned));
		out += fmt::format("; takes: {} ({:.1f} us mean, {:.2f} us waiting for the composer's apply ({:.1f} us max); {} entries composed again, the player's and projectiles' {}), "
						   "{} tables made, {} keys changed",
			takes, mean(load(g_stats.takeNs), takes), mean(load(g_stats.takeWaitNs), takes), load(g_stats.takeWaitMaxNs) / 1000.0, load(g_stats.takeComposed),
			load(g_stats.mainEntries), load(g_stats.mainTables), load(g_stats.mainChanged));
		out += fmt::format("; events: {} scene updates, {} fade notes ({} off the main thread), {} bound publishes ({} bounds read), {} child edits ({} walks, {} "
						   "ordinal passes, {:.1f} us mean, {:.1f} us max), {} watched late; records: {} nodes, {} properties, {} alphas, {} geometries",
			load(g_stats.updates), load(g_stats.fadeNotes), load(g_stats.fadeNotesOff), load(g_stats.boundPublishes), load(g_stats.boundsRead), load(g_stats.edits),
			load(g_stats.editWalks), load(g_stats.editOrdinals), mean(load(g_stats.editNs), load(g_stats.edits)), load(g_stats.editMaxNs) / 1000.0,
			load(g_stats.watchedLate), Nodes().Size(), Properties().Size(), Alphas().Size(), Geometries().Size());
		if (Simulation::Publication::Reads(Family::Scene))
			out += fmt::format(", read {} other halves from records and {} live (no record: movers {}, written or settling {}, roots' dependents {}); lights: {} from records, {} the main thread's read live, {} with no record read live",
				load(g_stats.readRecord), load(g_stats.readLive), load(g_stats.readLiveBy[0]), load(g_stats.readLiveBy[1]), load(g_stats.readLiveBy[2]),
				load(g_lights.readRecord) + load(g_lightReadTracked), load(g_lights.readMain), load(g_lights.readNoRecord));
		if (Simulation::Publication::Free())
			out += fmt::format(" (of the records, {} from the tracked lights after the seal)", load(g_lightReadTracked));
		if (Simulation::Publication::Observes(Family::Scene))
			out += fmt::format("; observe bounds at the seal: {} checked, {} stale (last written by a watch {}, a publish {}, the particles job {}, a root update {})",
				g_boundChecks.load(std::memory_order_relaxed), g_boundStale.load(std::memory_order_relaxed), g_boundStaleBySource[1].load(std::memory_order_relaxed),
				g_boundStaleBySource[2].load(std::memory_order_relaxed), g_boundStaleBySource[3].load(std::memory_order_relaxed), g_boundStaleBySource[0].load(std::memory_order_relaxed));
		out += fmt::format("; lights: {} tracked, {} forgotten, {} swept, {} refreshed, {} keyed again, {} hidden updates, {} tables, {} in the last",
			load(g_lights.tracked), load(g_lights.forgotten), load(g_lights.swept), load(g_lights.refreshed), load(g_lights.rekeyed), load(g_lights.hidden),
			load(g_lights.tables), load(g_lights.sealed));
		std::size_t placements = 0, pending = 0;
		for (auto& shard : g_placements) {
			const std::scoped_lock lock(shard.lock);
			placements += shard.map.size();
			for (const auto& [geometry, entry] : shard.map)
				pending += entry.worldUpdated ? 0u : 1u;
		}
		out += fmt::format("; {} placements held ({} pending the world update; {} seeded before it, {} pending reads), {} read", placements, pending,
			load(g_stats.seedsBeforeUpdate), load(g_stats.placementPending), g_stats.placementReads.load(std::memory_order_relaxed));
		out += "; " + Engine::LiveReads::Line() + fmt::format(" ({} chain reads of objects out of the world)", g_leftReads.load(std::memory_order_relaxed));
		out += fmt::format("; portal gate chains from records: {} of geometries, {} of nodes", load(g_stats.gateGeometries), load(g_stats.gateNodes));
		out += fmt::format("; particles jobs {} ({} keys published at their end), {} watched root updates", g_particleJobs.load(std::memory_order_relaxed),
			g_particleKeysPublished.load(std::memory_order_relaxed), g_rootUpdates.load(std::memory_order_relaxed));
		out += fmt::format("; in-world attaches and detaches while an update's copy group ran: {} on the main thread, {} on others", load(g_groupEdits.main),
			load(g_groupEdits.other));
		if (SeedsAtAttach())
			out += fmt::format("; seeded at in-world attaches: {} attaches ({} geometries, {:.1f} us mean, {:.1f} us max on the attaching thread), {} subtrees left the "
							   "world ({} geometries); rows composed at their sample from them {} ({} missing a record); kept sets with every new entry from them {}; observe: {} checked, {} differ",
				load(g_stats.worldAttaches), load(g_stats.worldGeometries), mean(load(g_stats.worldNs), load(g_stats.worldAttaches)), load(g_stats.worldMaxNs) / 1000.0,
				load(g_stats.worldLeaves), load(g_stats.worldLeft), load(g_stats.composedNow), load(g_stats.composedNowMissing), load(g_stats.setsFromRecords),
				load(g_stats.seedChecked), load(g_stats.seedDiffer));
		if (Simulation::Publication::Observes(Family::Scene)) {
			static constexpr std::array<const char*, 2> kSites{ "items", "root dependents" };
			for (std::size_t site = 0; site < 2; ++site)
				out += fmt::format("; observe {}: lane passes {} checked, {} no record, {} differ; main-only passes {} checked, {} no record, {} differ", kSites[site],
					load(g_stats.checked[site][0]), load(g_stats.noRecord[site][0]), load(g_stats.mismatched[site][0]), load(g_stats.checked[site][1]),
					load(g_stats.noRecord[site][1]), load(g_stats.mismatched[site][1]));
			out += "; fields differing (lane/main-only):";
			for (std::size_t f = 0; f < kFields; ++f)
				out += fmt::format(" {} {}/{}", kFieldNames[f], load(g_fields[f][0]), load(g_fields[f][1]));
			out += fmt::format("; lights: {} in the last table;", load(g_lights.sealed));
			out += " checked/no record/differ by owner:";
			for (std::size_t o = 0; o < kLightOwners; ++o)
				out += fmt::format(" {} {}/{}/{}", kLightOwnerNames[o], load(g_lightObserve.checked[o]), load(g_lightObserve.noRecord[o]), load(g_lightObserve.mismatched[o]));
			out += "; light fields differing:";
			for (std::size_t f = 0; f < kLightFields; ++f)
				out += fmt::format(" {} {}", kLightFieldNames[f], load(g_lightObserve.fields[f]));
		}
		return out;
	}
}
