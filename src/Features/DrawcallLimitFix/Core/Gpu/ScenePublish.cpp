// The simulation publication's scene family: the placement rows' other half, kept from events and composed at the lane's seal. See
// ScenePublish.h.

#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Gpu/AttachSeed.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndex.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTreeCheck.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTreeLane.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"

#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AlwaysRender.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedCheck.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CullInputs.h"
#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Publication.h"
#include "Utils/Switches.h"

#include <ORGModuleServices/Async/InboxQueue.h>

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
#include <semaphore>
#include <shared_mutex>
#include <thread>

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
		struct PlacementEntry
		{
			Placement values;
			bool read = false;  // read since its last take: a second read finds it settled
			// The take holds the place the engine's world update wrote. A seed taken before that update (SeedAttached) does not: it
			// is Pending until a write hook takes it again.
			bool worldUpdated = true;
		};

		struct IndexTypes
		{
			using NodeValues = ScenePublish::NodeValues;
			using PropertyValues = ScenePublish::PropertyValues;
			using AlphaValues = ScenePublish::AlphaValues;
			using PlacementEntry = ScenePublish::PlacementEntry;
			using GeometryRef = RE::NiPointer<RE::BSGeometry>;
			using NodeRef = RE::NiPointer<RE::NiAVObject>;
			using GateKind = GateNode::Kind;
			using FormType = RE::FormType;
			using FormID = RE::FormID;
		};
		using Index = SceneIndex<IndexTypes>;
		using Structure = Index::Structure;

		// Never destroyed: nothing may release engine objects at the process's end.
		Index& g_index = *new Index(g_seq, &Wake);

		/**
		* @brief The detach check (dclf.detach_check): a second index, fed with the same edits by handlers that walk the live graph and take a
		* detached subtree out at once, to compare the index with. Edits are serialized while it is on, so both see them in one order, and the
		* late leaves are finished before anything reads both. The family's edit counts double.
		*/
		struct DetachCheck
		{
			std::atomic<std::uint64_t> order{ 0 };
			Index walked{ order, nullptr };
			std::recursive_mutex lock;
			std::uint64_t every = 0;  // a comparison after this many in-world detaches, 0: only when asked (CheckIndex)
			std::uint64_t detaches = 0;
			std::atomic<std::uint64_t> checks{ 0 }, differences{ 0 };
		};
		DetachCheck* g_check = nullptr;  // set at install, before any edit, and never changed

		/** @brief a_edit(index), and with the check on the same for its second index, with no other edit between them. */
		template <class Edit>
		void ForIndexes(Edit&& a_edit)
		{
			if (!g_check) {
				a_edit(g_index);
				return;
			}
			const std::scoped_lock lock(g_check->lock);
			a_edit(g_index);
			a_edit(g_check->walked);
		}

		/**
		* @brief The scene tree's comparison with the index (dclf.tree_index over 1), at the cuts. Both get an edit under one lock, outside every
		* other, so at a cut they have the same edits.
		*/
		struct TreeCheck
		{
			std::recursive_mutex lock;
			std::uint64_t every = 0;  // at every so many cuts
			std::uint64_t cuts = 0;   // the lane's
			std::atomic<std::uint64_t> checks{ 0 }, values{ 0 }, differences{ 0 }, early{ 0 }, ns{ 0 };
		};
		TreeCheck* g_treeCheck = nullptr;  // set at install, before any edit, and never changed

		/** @brief For the length of an edit of both. */
		std::unique_lock<std::recursive_mutex> TreeEdit() { return g_treeCheck ? std::unique_lock(g_treeCheck->lock) : std::unique_lock<std::recursive_mutex>(); }

		/** @brief Whether a_index is the check's, whose detaches walk the live graph. */
		bool Walks(const Index& a_index) { return &a_index != &g_index; }

		// ---- Placements: the in-world geometries' transform halves, taken in write hooks ----

		std::atomic<PlacementSampler> g_placementSampler{ nullptr };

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
		* @brief Takes a_geometry's placement now, and its palette when a_palette. In a write hook, with the geometry alive. An attach's
		* seed makes the record; otherwise only a held one is taken. A skin kept from its reference's earlier 3D names bones in that 3D's freed skeleton:
		* it gets no palette. a_worldUpdated: the engine's world update has written the place (false only for a seed taken before it).
		* a_seed: the number of the attach that seeds it, 0 for a writer's publish.
		*/
		void TakePlacement(Index& a_index, const RE::BSGeometry& a_geometry, std::uint64_t a_seed, bool a_palette, bool a_worldUpdated = true)
		{
			const auto sample = g_placementSampler.load(std::memory_order_acquire);
			if (!sample)
				return;
			auto& shard = a_index.PlacementShardOf(&a_geometry);
			const std::scoped_lock lock(shard.lock);
			auto it = shard.map.find(&a_geometry);
			if (it == shard.map.end()) {
				if (!a_seed)
					return;
				it = shard.map.try_emplace(&a_geometry).first;
			}
			it->second.ticket = (std::max)(it->second.ticket, a_seed);
			// The check's index holds the keys alone.
			if (Walks(a_index))
				return;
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

		std::atomic<std::uint64_t> g_leftReads{ 0 }, g_awayWrites{ 0 };

		/**
		* @brief Whether a writer's publish moves a structure's placement: only while it is the world's. One that left may still be drawn until
		* the next publication, at its last in-world place. g_index.structureLock held.
		*/
		bool WriterMoves(const std::pair<const void*, Structure>& a_held)
		{
			if (!a_held.second.world || !a_held.second.geometry)
				return false;
			if (!g_index.Away(a_held.first, a_held.second))
				return true;
			g_awayWrites.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		struct Counters
		{
			std::atomic<std::uint64_t> keptSets{ 0 }, entries{ 0 }, duplicates{ 0 }, keptNs{ 0 }, keptMaxNs{ 0 }, seeded{ 0 };
			std::atomic<std::uint64_t> seals{ 0 }, sealNs{ 0 }, sealMaxNs{ 0 }, sealComposed{ 0 }, installs{ 0 }, installNs{ 0 }, installMaxNs{ 0 }, installComposed{ 0 }, sealLightsNs{ 0 }, sealDirtyNs{ 0 };
			/** @brief The lane at the seals' or takes' cuts: from a cut's sending to its start, and the table's making. */
			struct Cuts
			{
				std::atomic<std::uint64_t> waitNs{ 0 }, waitMaxNs{ 0 }, makeNs{ 0 }, makeMaxNs{ 0 };
			} sealCuts, takeCuts;
			std::atomic<std::uint64_t> cutsShared{ 0 }, cutsSharedMax{ 0 };  // cuts that got another one's table, and the most cuts one table was made for
			std::atomic<std::uint64_t> sealObserveNs{ 0 }, sealComposeNs{ 0 }, sealCopyNs{ 0 }, takeMaxNs{ 0 };
			std::atomic<std::uint64_t> composerPasses{ 0 }, composerNs{ 0 }, composerMaxNs{ 0 }, composerComposed{ 0 }, composerInstalls{ 0 };
			std::atomic<std::uint64_t> tablesMade{ 0 }, changed{ 0 }, missing{ 0 }, pruned{ 0 }, pruneNs{ 0 }, pruneSliceMaxNs{ 0 };
			std::atomic<std::uint64_t> mainEntries{ 0 }, takes{ 0 }, takeNs{ 0 }, takeComposed{ 0 }, mainTables{ 0 }, mainChanged{ 0 };
			std::atomic<std::uint64_t> fadeNotes{ 0 }, fadeNotesOff{ 0 }, updates{ 0 }, boundPublishes{ 0 }, boundsRead{ 0 };
			std::atomic<std::uint64_t> watchedLate{ 0 };
			std::atomic<std::uint64_t> readRecord{ 0 }, readLive{ 0 };
			// Free and observe: records seeded at in-world attaches, subtrees leaving the world, rows composed at their sample from them.
			std::atomic<std::uint64_t> worldAttaches{ 0 }, worldGeometries{ 0 }, worldNs{ 0 }, worldMaxNs{ 0 };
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
		* none, and its nearest ordered node. a_bound takes its nearest reference. Mirrors FrameValues' KeysOf, the move keys WriterPublish's index uses.
		*/
		void KeysOf(const RE::NiAVObject& a_node, std::vector<const void*>& a_out, Index::BoundNode* a_bound = nullptr)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			a_out.clear();
			a_out.push_back(&a_node);
			bool reference = false;
			std::uint16_t up = 0;
			for (const RE::NiAVObject* at = &a_node; at; at = at->parent, ++up)
				if (const auto* owner = at->GetUserData()) {  // lifetime-ok: in the event that names the node
					if (!reference && a_bound) {
						a_bound->owner = owner;
						a_bound->ownerAt = up;
						a_bound->ownerType = owner->GetFormType();
						a_bound->ownerID = owner->GetFormID();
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
		* alive: on the thread of an event that names it. a_ticket: the in-world attach it is seeded for, 0 for none.
		*/
		void WatchNode(Index& a_index, const RE::NiAVObject* a_node, std::uint64_t a_ticket)
		{
			if (!a_node || a_index.BoundSince(a_node, a_ticket))
				return;
			auto& nodes = a_index.nodes;
			if (a_ticket)
				nodes.Enter(a_node, a_ticket);
			else
				nodes.Watch(a_node, 0);
			const auto seq = NextSeq();
			auto values = ReadNode(*a_node);
			values.boundSource = 1;
			values.boundThread = static_cast<std::uint32_t>(::GetCurrentThreadId());
			nodes.Write(a_node, seq, [&](NodeValues& a_values) {
				a_values = values;
				return true;
			});
			Index::BoundNode bound;
			bound.node.reset(const_cast<RE::NiAVObject*>(a_node));
			KeysOf(*a_node, bound.keys, &bound);
			for (const RE::NiAVObject* at = a_node->parent; at && bound.chain.size() < Engine::kMaxParentDepth; at = at->parent)
				bound.chain.push_back(at);
			bound.world = a_ticket != 0;
			bound.ticket = a_ticket;
			a_index.Bind(a_node, std::move(bound));
		}

		/**
		* @brief Watches a node a property of the in-world a_geometry names from now on, outside an attach. The geometry may leave the world
		* meanwhile: its leave may have listed the nodes already, so the node is then taken out here.
		*/
		void WatchNodeOf(Index& a_index, const RE::NiAVObject* a_node, const void* a_geometry)
		{
			if (!a_node)
				return;
			std::uint64_t ticket = 0;
			if (!a_index.InWorld(a_geometry, &ticket)) {
				WatchNode(a_index, a_node, 0);
				return;
			}
			WatchNode(a_index, a_node, ticket);
			if (!a_index.InWorld(a_geometry))
				a_index.Unbind(a_node, ticket);
		}

		/** @brief A watched node's keys made again after an attach moved it, and its bound read now. Any thread. */
		void RekeyNode(Index& a_index, const RE::NiAVObject* a_node)
		{
			{
				std::shared_lock lock(a_index.boundLock);
				if (!a_index.boundNodes.contains(a_node))
					return;
			}
			Index::BoundNode now;
			KeysOf(*a_node, now.keys, &now);
			{
				const std::unique_lock lock(a_index.boundLock);
				const auto it = a_index.boundNodes.find(a_node);
				if (it == a_index.boundNodes.end())
					return;
				it->second.owner = now.owner;
				it->second.ownerAt = now.ownerAt;
				it->second.ownerType = now.ownerType;
				it->second.ownerID = now.ownerID;
				a_index.Rekey(a_node, it->second, std::move(now.keys));
			}
			a_index.nodes.Refresh(a_node, [&](NodeValues& a_values) {
				const auto& bound = a_node->worldBound;
				const float values[4]{ bound.center.x, bound.center.y, bound.center.z, bound.radius };
				if (std::memcmp(a_values.bound, values, sizeof(values)) == 0)
					return false;
				std::memcpy(a_values.bound, values, sizeof(values));
				return true;
			});
		}

		/** @brief a_property's, and a_alpha's, values now into a record's. Whether they changed. */
		bool ReadPropertyInto(const void* a_property, PropertyValues& a_values)
		{
			const auto before = a_values;
			a_values = ReadProperty(*static_cast<const RE::BSShaderProperty*>(a_property), true);
			return std::memcmp(&before, &a_values, sizeof(before)) != 0;
		}
		bool ReadAlphaInto(const void* a_alpha, AlphaValues& a_values)
		{
			const auto flags = static_cast<const RE::NiAlphaProperty*>(a_alpha)->alphaFlags;
			return std::exchange(a_values.flags, flags) != flags;
		}

		/** @brief One more in-world geometry uses a_property, read now when a_read or when the index does not hold it. */
		void UseProperty(Index& a_index, const RE::BSShaderProperty* a_property, bool a_read)
		{
			if (a_property && (a_read || !a_index.properties.AddUser(a_property)))
				a_index.properties.Use(a_property, [&](PropertyValues& a_values) { return ReadPropertyInto(a_property, a_values); });
		}

		void UseAlpha(Index& a_index, const RE::NiAlphaProperty* a_alpha, bool a_read)
		{
			if (a_alpha && (a_read || !a_index.alphas.AddUser(a_alpha)))
				a_index.alphas.Use(a_alpha, [&](AlphaValues& a_values) { return ReadAlphaInto(a_alpha, a_values); });
		}

		/**
		* @brief a_node's part in the portal culls, if any, as the engine's OnVisible of its exact class acts: a room, a portal shared node, or
		* a multibound node with its cull mode and whether its shape is tested. On the editing thread.
		*/
		std::optional<Index::GateAt> GateOf(const RE::NiAVObject& a_node)
		{
			constexpr std::uint32_t kAlwaysDraw = 1u << 11;
			const auto kind = GateKindOf(a_node);
			if (!kind)
				return std::nullopt;
			if (*kind == GateNode::Kind::Shared)
				return Index::GateAt{ 0, *kind };
			const auto& data = static_cast<const RE::BSMultiBoundNode&>(a_node).GetRuntimeData();
			return Index::GateAt{ 0, *kind, static_cast<std::uint8_t>(data.cullingMode),
				*kind == GateNode::Kind::MultiBound && data.multiBound && !(Engine::FlagsOf(&a_node) & kAlwaysDraw) };
		}

		/** @brief Whether the main thread writes what a_reference, of form type a_type, owns: the player's parts and the projectiles. */
		bool MainOwner(const void* a_reference, RE::FormType a_type)
		{
			static const void* const player = RE::PlayerCharacter::GetSingleton();
			return a_reference == player || (a_type >= RE::FormType::ProjectileMissile && a_type <= RE::FormType::ProjectileBarrier);
		}

		/**
		* @brief a_geometry's chain: its parents, its nearest ordered node, the fade nodes and portal gates on it, and whether the main thread
		* writes it.
		*/
		void WalkChain(const RE::BSGeometry& a_geometry, Structure& a_out, const void* a_detaching = nullptr)
		{
			static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
			a_out.chain.clear();
			a_out.gates.clear();
			a_out.fadeNodes.clear();
			a_out.owners.clear();
			a_out.ownersAt.clear();
			a_out.ownerForms.clear();
			a_out.ordered = nullptr;
			a_out.orderedIndex = kNotFound;
			a_out.ownerType = RE::FormType::None;
			a_out.ownerID = 0;
			a_out.mainOwned = false;
			const auto own = [&](const RE::NiAVObject& a_object) {
				const auto* owner = Engine::Lifetime::ReferenceOf(a_object);
				if (!owner)
					return;
				if (a_out.owners.empty()) {
					a_out.ownerType = owner->GetFormType();
					a_out.ownerID = owner->GetFormID();
					a_out.mainOwned = MainOwner(owner, a_out.ownerType);
				}
				a_out.owners.push_back(owner);
				a_out.ownerForms.push_back({ owner->GetFormType(), owner->GetFormID() });
				a_out.ownersAt.push_back(static_cast<std::uint16_t>(a_out.chain.size()));
			};
			own(a_geometry);
			// A detaching node ends the chain: what is above it is no longer the geometry's.
			if (&a_geometry == a_detaching)
				return;
			for (RE::NiAVObject* node = a_geometry.parent; node && a_out.chain.size() < Engine::kMaxParentDepth; node = node == a_detaching ? nullptr : node->parent) {
				a_out.chain.push_back(node);
				if (auto gate = GateOf(*node)) {
					gate->at = static_cast<std::uint16_t>(a_out.chain.size() - 1);
					a_out.gates.push_back(*gate);
				}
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
		void OrdinalsUnder(const RE::NiNode& a_node, const void* a_skip, Index::Ordinals& a_out)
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
			if (!g_index.nodes.Get(a_property->fadeNode, fade))
				return false;
			const auto row = LodFadeNodeRow(a_property->flags, fade.bound, fade.lodType, fade.ignoreFade);
			std::memcpy(a_out, row.data(), sizeof(a_out));
			return true;
		}

		/**
		* @brief An entry's other half from the records: false when one it needs is missing. a_place is the geometry's. Mirrors
		* FrameValues' StoreListedRoot, StoreFadeNode and StoreForwardSort.
		*/
		bool Compose(const void* a_geometry, const void* a_listedRoot, bool a_layer, const Index::SortPlace& a_place, OtherHalf& a_out, EntryKeys& a_keys)
		{
			a_keys = {};
			a_keys.keys[EntryKeys::kGeometry] = a_geometry;
			a_keys.keys[EntryKeys::kRoot] = a_listedRoot;
			std::memset(&a_out, 0, sizeof(a_out));
			GeometryValues geometry;
			if (!a_place.held || !g_index.geometries.Get(a_geometry, geometry))
				return false;
			a_keys.keys[EntryKeys::kProperty] = geometry.property;
			a_keys.keys[EntryKeys::kAlpha] = geometry.alpha;
			// The sun entry: the listed root's bound, or an unbounded sphere.
			NodeValues root;
			if (a_listedRoot) {
				if (!g_index.nodes.Get(a_listedRoot, root))
					return false;
			}
			if (a_listedRoot && root.bound[3] >= 0.0f)
				std::memcpy(a_out.half, root.bound, sizeof(root.bound));
			else
				a_out.half[3] = std::numeric_limits<float>::max();
			// The fade node.
			PropertyValues property;
			const bool hasProperty = geometry.property && g_index.properties.Get(geometry.property, property);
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
				if (!g_index.alphas.Get(geometry.alpha, alpha))
					return false;
				blended = (alpha.flags & 1) != 0;
			}
			if (!blended && hasProperty && property.lighting)
				blended = property.materialAlpha < 1.0f;
			const void* fadeNode = hasProperty ? property.fadeNode : nullptr;
			std::uint32_t fadeIndex = kNotFound;
			bool fadeOnChain = false;
			for (const auto& [node, index] : a_place.fadeNodes)
				if (node == fadeNode) {
					fadeOnChain = true;
					fadeIndex = index;
				}
			bool fading = false;
			if (fadeOnChain) {
				NodeValues fade;
				if (!g_index.nodes.Get(fadeNode, fade))
					return false;
				fading = fade.currentFade < 1.0f;
			}
			if (blended || fading) {
				const void* sort = a_place.ordered;
				if (!sort && fading)
					sort = fadeNode;
				const std::uint32_t index = a_place.ordered ? a_place.orderedIndex : fadeIndex;
				a_keys.keys[EntryKeys::kSort] = sort;
				if (sort && index != kNotFound) {
					NodeValues node;
					if (!g_index.nodes.Get(sort, node))
						return false;
					std::uint32_t key = index;
					if (sort == fadeNode && !a_place.ordered)
						key = 0xFFFFu - (std::min)(key, 0xFFFEu);
					a_out.half[8] = node.bound[0];
					a_out.half[9] = node.bound[1];
					a_out.half[10] = node.bound[2];
					a_out.half[11] = std::bit_cast<float>(key + 1);
				}
			} else
				a_keys.keys[EntryKeys::kSort] = a_place.ordered;
			// The layer's fade node.
			if (a_layer && geometry.layer) {
				a_keys.keys[EntryKeys::kLayer] = geometry.layer;
				PropertyValues layer;
				if (!g_index.properties.Get(geometry.layer, layer))
					return false;
				a_keys.keys[EntryKeys::kLayerFade] = layer.fadeNode;
				if (!FadeRow(&layer, a_out.layerFade))
					return false;
			} else if (a_layer) {
				a_out.layerFade[3] = -1.0f;
			}
			return true;
		}

		// ---- The composed state: the kept set, its values and the index from record keys to entries ----

		/** @brief The composer's lane's own: only its pass has one (ComposerPass), and everything that reads or changes it takes it from there. */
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
			ankerl::unordered_dense::set<const void*> changed;  // move keys of entries whose value changed since the last seal's table
			std::vector<const void*> requeue;  // a take's fade keys that its table couldn't show: the next seal's
			std::shared_ptr<const SceneTable> table;  // the last one made
			std::uint64_t version = 0;                // its version
		};
		// Changed keys wait in the lists, leaves wait, or a prune is due: a pass is wanted.
		std::atomic<bool> g_dirtyPending{ false }, g_leavesDue{ false }, g_pruneDue{ false }, g_treeDue{ false };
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

		/** @brief a_entries of a_kept composed into a_out, in parallel when many. */
		void ComposeAll(const Kept& a_kept, const std::vector<std::uint32_t>& a_entries, std::vector<Composed>& a_out)
		{
			a_out.resize(a_entries.size());
			const auto entryOf = [&](std::size_t a_at) -> const Entry& { return a_kept.entries[a_entries[a_at]]; };
			const auto run = [&](std::size_t a_begin, std::size_t a_end) {
				g_index.ForSortPlaces(
					a_begin, a_end, [&](std::size_t a_at) -> const void* { return entryOf(a_at).geometry.get(); },
					[&](std::size_t a_at, const Index::SortPlace& a_place) {
						const auto& entry = entryOf(a_at);
						auto& out = a_out[a_at];
						if (!entry.geometry) {
							out = {};
							return;
						}
						out.valid = Compose(entry.geometry.get(), entry.listedRoot.get(), entry.layer, a_place, out.value, out.keys);
					});
			};
			if (a_entries.size() > 64)
				RenderGraph::Frame::SharedExecutor().ParallelFor("CS.SimPub.Scene", a_entries.size(), 32, run);
			else
				run(0, a_entries.size());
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
		void AddKeys(const Entry& a_entry, KeySet& a_changed)
		{
			a_changed.insert(a_entry.geometry.get());
			if (a_entry.listedRoot)
				a_changed.insert(a_entry.listedRoot.get());
		}

		/** @brief Compositions into the state. The move keys of the entries whose value changed go to a_changed. */
		template <class Keys>
		void ApplyAll(State& a_state, const std::vector<std::uint32_t>& a_entries, const std::vector<Composed>& a_composed, Keys& a_changed)
		{
			for (std::size_t i = 0; i < a_entries.size(); ++i)
				if (Apply(a_state, a_entries[i], a_composed[i]))
					AddKeys(a_state.kept->entries[a_entries[i]], a_changed);
		}

		/** @brief The entries of a_state's set that read the keys, sorted and once each. */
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

		/** @brief The entries that read a_keys, or the keys an earlier table left over, composed again. Returns how many. */
		std::size_t ComposeKeys(State& a_state, std::vector<const void*>& a_keys, ankerl::unordered_dense::set<const void*>& a_changed)
		{
			a_keys.insert(a_keys.end(), a_state.requeue.begin(), a_state.requeue.end());
			a_state.requeue.clear();
			std::vector<std::uint32_t> entries;
			EntriesOf(a_state, a_keys, entries);
			std::vector<Composed> composed;
			ComposeAll(*a_state.kept, entries, composed);
			ApplyAll(a_state, entries, composed, a_changed);
			return entries.size();
		}

		/** @brief An engine reference the index let go of, to the engine lane. */
		constexpr auto kToEngineLane = [](auto&& a_reference) { EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(a_reference))); };

		/**
		* @brief Installs a new kept set. Entries the last set held keep their values unless a_dirty names one of their records; the rest are
		* composed. The records nothing reads any more go every few sets.
		*/
		void Install(State& a_state, std::shared_ptr<const Kept> a_kept, std::vector<const void*>& a_dirty)
		{
			const auto start = NowNs();
			const std::size_t count = a_kept->entries.size();
			// The last set's entries whose records changed: composed again, not carried.
			ankerl::unordered_dense::set<EntryKey, EntryKeyHash> dirty;
			const auto previous = a_state.kept;
			a_dirty.insert(a_dirty.end(), a_state.requeue.begin(), a_state.requeue.end());
			a_state.requeue.clear();
			if (previous) {
				std::vector<std::uint32_t> touched;
				EntriesOf(a_state, a_dirty, touched);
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
			std::vector<Composed> composed;
			ComposeAll(*a_kept, compose, composed);
			std::vector<std::uint32_t> mainEntries;
			constexpr std::size_t kSlice = 64;  // a hold's share, as in ForSortPlaces
			for (std::size_t begin = 0; begin < count; begin += kSlice) {
				const std::shared_lock structures(g_index.structureLock);
				for (std::size_t i = begin; i < (std::min)(count, begin + kSlice); ++i)
					if (const auto& entry = a_kept->entries[i]; entry.geometry)
						if (const auto it = g_index.structures.find(entry.geometry.get()); it != g_index.structures.end() && it->second.mainOwned)
							mainEntries.push_back(static_cast<std::uint32_t>(i));
			}
			State next;
			next.kept = std::move(a_kept);
			next.keys = std::move(a_state.keys);
			next.index = std::move(a_state.index);
			next.changed = std::move(a_state.changed);
			next.table = std::move(a_state.table);
			next.version = a_state.version;
			next.values.resize(count);
			next.valid.assign(count, 0);
			// Carried entries: their values as composed last.
			for (std::size_t i = 0; i < count; ++i) {
				const auto& entry = next.kept->entries[i];
				if (!entry.geometry || !previous)
					continue;
				if (const auto old = previous->at.find(EntryKey{ entry.geometry.get(), entry.listedRoot.get() }); old != previous->at.end()) {
					next.values[i] = a_state.values[old->second];
					next.valid[i] = a_state.valid[old->second];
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
			// New and dirty entries.
			for (std::size_t c = 0; c < compose.size(); ++c) {
				const auto i = compose[c];
				Apply(next, i, composed[c]);
				AddKeys(next.kept->entries[i], next.changed);
			}
			next.mainEntries = std::move(mainEntries);
			g_stats.installComposed.fetch_add(compose.size(), std::memory_order_relaxed);
			g_stats.mainEntries.store(next.mainEntries.size(), std::memory_order_relaxed);
			a_state = std::move(next);
			// Every few sets, since a set mostly carries the last one's entries. A pass does it when no cut waits.
			static std::uint64_t installs = 0;
			if (++installs % 8 == 0)
				g_pruneDue.store(true, std::memory_order_release);
			const auto ns = NowNs() - start;
			g_stats.installs.fetch_add(1, std::memory_order_relaxed);
			g_stats.installNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.installMaxNs, ns);
		}

		// ---- The composer: composes the entries whose records changed, off the main thread ----

		// A pass is queued.
		std::atomic<bool> g_woken{ false };
		// The last pass's start. Writes within kPassGapNs of it wait for a later write or the next cut, so a burst of writes
		// makes a few passes, not one per write.
		std::atomic<std::uint64_t> g_lastPassNs{ 0 };
		constexpr std::uint64_t kPassGapNs = 100'000;

		void ComposerPass();
		void SweepLights();

		org::async::SerializedTaskPump& ComposerLane()
		{
			// Never destroyed: writers may still wake it while the process tears down.
			static auto& lane = RenderGraph::Frame::MakeLane({ "CS.SimPub.Scene composer", RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
				[] { ComposerPass(); });
			return lane;
		}

		/** @brief A detach, a delayed wake or a pass with more to do: a pass for what waits, whatever the gap. */
		void WakeWaiting()
		{
			const bool waits = g_dirtyPending.load(std::memory_order_acquire) || g_leavesDue.load(std::memory_order_acquire) || g_pruneDue.load(std::memory_order_acquire) ||
			                   g_treeDue.load(std::memory_order_acquire);
			if (waits && !g_woken.exchange(true, std::memory_order_acq_rel))
				(void)ComposerLane().Notify();
		}

		// A wake is posted for the gap's end: the last writes of a burst are composed then, not at the next cut.
		std::atomic<bool> g_delayedWake{ false };

		void WakeFor(std::atomic<bool>& a_due)
		{
			if (!a_due.load(std::memory_order_relaxed))
				a_due.store(true, std::memory_order_release);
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

		void Wake() { WakeFor(g_dirtyPending); }
		/** @brief A message for the scene tree was sent. Any thread. */
		void WakeTree() { WakeFor(g_treeDue); }

		/** @brief The main thread's seal or take, on its way to the lane: the step that gets the table the lane makes for it. */
		struct Cut
		{
			bool seal = false;
			std::shared_ptr<SceneStep> step;
			std::uint64_t sentNs = 0;
		};
		org::async::InboxQueue<Cut>& Cuts()
		{
			// Never destroyed, as the lane.
			static auto* cuts = new org::async::InboxQueue<Cut>();
			return *cuts;
		}
		// Cuts sent and not taken by the lane yet: its long work stops for them.
		std::atomic<std::uint32_t> g_cutsWaiting{ 0 };
		bool CutsWait() { return g_cutsWaiting.load(std::memory_order_relaxed) != 0; }

		/** @brief Every record's dirty key a_drain names, sorted and once each (the structure's with the changed ones). */
		std::vector<const void*> TakeDirty(Drain a_drain)
		{
			std::vector<const void*> keys;
			g_index.nodes.TakeDirty(keys, a_drain);
			if (a_drain != Drain::Fade) {
				g_index.properties.TakeDirty(keys, a_drain);
				g_index.alphas.TakeDirty(keys, a_drain);
				g_index.geometries.TakeDirty(keys, a_drain);
				const std::unique_lock lock(g_index.structureLock);
				keys.insert(keys.end(), g_index.structureDirty.begin(), g_index.structureDirty.end());
				g_index.structureDirty.clear();
			}
			std::ranges::sort(keys);
			keys.erase(std::ranges::unique(keys).begin(), keys.end());
			return keys;
		}

		std::string KindsOf(const IndexReport& a_report)
		{
			std::string kinds;
			for (const auto& kind : a_report.kinds) {
				kinds += fmt::format("; {} x{}:", kind.name, kind.count);
				for (const auto& example : kind.examples)
					kinds += " " + example + ",";
			}
			return kinds;
		}

		// ---- The leaves: what in-world detaches left to be taken out of the index (SceneIndex::LeaveSlice), on the composer's lane ----

		constexpr std::uint64_t kShareNs = 1'000'000;  // a pass's share of the leaves, and of a prune, before it gives the lane back
		std::uint64_t g_probeNs = 0;                   // dclf.leave_probe, set at install

		struct LeaveStats
		{
			std::atomic<std::uint64_t> noted{ 0 }, cuts{ 0 }, unseen{ 0 }, repeats{ 0 }, underLeft{ 0 }, noteNs{ 0 }, noteMaxNs{ 0 };
			std::atomic<std::uint64_t> finished{ 0 }, geometries{ 0 }, nodes{ 0 }, newer{ 0 }, again{ 0 }, late{ 0 };
			std::atomic<std::uint64_t> ns{ 0 }, slices{ 0 }, heldMaxNs{ 0 }, waitMaxNs{ 0 }, queueMax{ 0 };
		} g_leaves;

		/** @brief The lane's leave under way. With the check on, used under its lock. */
		Index::LeaveRun& LaneLeave()
		{
			static auto* run = new Index::LeaveRun();
			return *run;
		}

		/** @brief Slices of the index's leaves noted up to a_before, while a_more(). */
		template <class More>
		Index::LeaveState RunLeaves(std::uint64_t a_before, More&& a_more)
		{
			Index::LeaveWork work;
			auto state = Index::LeaveState::More;
			const auto start = NowNs();
			std::uint64_t slices = 0;
			do {
				state = g_index.LeaveSlice(LaneLeave(), [] { return SceneCapture::SequenceFloor(); }, a_before, kToEngineLane, work);
				++slices;
			} while (state == Index::LeaveState::More && a_more());
			g_leaves.finished.fetch_add(work.leaves, std::memory_order_relaxed);
			g_leaves.geometries.fetch_add(work.geometries, std::memory_order_relaxed);
			g_leaves.nodes.fetch_add(work.nodes, std::memory_order_relaxed);
			g_leaves.newer.fetch_add(work.newer, std::memory_order_relaxed);
			g_leaves.again.fetch_add(work.again, std::memory_order_relaxed);
			g_leaves.late.fetch_add(work.late, std::memory_order_relaxed);
			g_leaves.slices.fetch_add(slices, std::memory_order_relaxed);
			g_leaves.ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
			AddMax(g_leaves.heldMaxNs, work.heldMaxNs);
			return state;
		}

		/** @brief With the check on, its lock, with every leave done: the check's index takes a subtree out at its detach. */
		std::unique_lock<std::recursive_mutex> FinishLeavesToCheck()
		{
			if (!g_check)
				return {};
			std::unique_lock lock(g_check->lock);
			(void)RunLeaves(~std::uint64_t{ 0 }, [] { return true; });
			return lock;
		}

		/** @brief An in-world detach was noted. Any thread. */
		void WakeLeaves()
		{
			AddMax(g_leaves.queueMax, g_index.leaves.load(std::memory_order_relaxed));
			g_leavesDue.store(true, std::memory_order_release);
			WakeWaiting();
		}

		/**
		* @brief A composer pass's share of the leaves. Each slice holds an index lock for its objects alone, and a cut waits for one slice
		* at most. Many waiting leaves are done without giving the lane back: composing can wait, since the next cut composes what is left.
		*/
		void LeavePass()
		{
			constexpr std::uint32_t kMany = 64;
			// A waiting cut has a pass of its own coming.
			if (CutsWait() || !g_leavesDue.exchange(false, std::memory_order_acq_rel))
				return;
			const auto start = NowNs();
			if (const auto oldest = g_index.OldestLeave(); oldest && start > oldest)
				AddMax(g_leaves.waitMaxNs, start - oldest);
			std::unique_lock<std::recursive_mutex> checked;
			if (g_check)
				checked = std::unique_lock(g_check->lock);
			const auto state = RunLeaves(g_probeNs ? start - g_probeNs : ~std::uint64_t{ 0 }, [&] {
				return !CutsWait() && (NowNs() - start < kShareNs || g_index.leaves.load(std::memory_order_relaxed) > kMany);
			});
			if (state == Index::LeaveState::More) {
				g_leavesDue.store(true, std::memory_order_release);
				WakeWaiting();
			} else if (state == Index::LeaveState::Waiting) {
				// For an older attach to end: looked at again soon, and less often the longer it takes.
				static std::atomic<bool> timer{ false };
				const auto oldest = g_index.OldestLeave();
				const auto age = oldest && start > oldest ? start - oldest : 0;
				if (!timer.exchange(true, std::memory_order_acq_rel))
					RenderGraph::Frame::DetachAfter(std::chrono::nanoseconds(std::clamp<std::uint64_t>(age / 4, 1'000'000, 100'000'000)), RenderGraph::Frame::Executor::Preparation,
						"CS.SimPub.Scene leaves", [] {
							timer.store(false, std::memory_order_release);
							g_leavesDue.store(true, std::memory_order_release);
							WakeWaiting();
						});
			}
		}

		/**
		* @brief A composer pass's share of the prune an install asked for: what left the world, the installed set does not read and no newer
		* set watches goes. In slices, so an index lock is held for one of them and a cut waits for one. A long prune gives the lane back
		* between its shares.
		*/
		void PrunePass(const State& a_state)
		{
			static Index::Pruning pruning;  // the lane's: one pass at a time
			static bool running = false;
			if (CutsWait() || (!g_pruneDue.exchange(false, std::memory_order_acq_rel) && !running))
				return;
			const auto start = NowNs();
			std::uint64_t version = 0;
			if (!running) {
				if (!a_state.kept)
					return;
				version = a_state.kept->version;
			}
			const auto unread = [&](std::vector<const void*>& a_keys) { std::erase_if(a_keys, [&](const void* a_key) { return a_state.index.contains(a_key); }); };
			std::size_t dropped = 0;
			const auto slice = [&](Index& a_index, Index::Pruning& a_pruning) {
				const auto at = NowNs();
				const bool more = a_index.PruneSlice(a_pruning, unread, kToEngineLane, dropped);
				AddMax(g_stats.pruneSliceMaxNs, NowNs() - at);
				return more;
			};
			if (g_check) {
				// Both indexes at once: a comparison may come between two edits, not between two prunes.
				const auto checked = FinishLeavesToCheck();
				ForIndexes([&](Index& a_index) {
					Index::Pruning whole;
					a_index.StartPrune(whole, version);
					while (slice(a_index, whole)) {}
				});
			} else {
				if (!running)
					g_index.StartPrune(pruning, version);
				running = true;
				while (running && !CutsWait() && NowNs() - start < kShareNs)
					running = slice(g_index, pruning);
				if (running) {
					g_pruneDue.store(true, std::memory_order_release);
					WakeWaiting();
				}
			}
			g_stats.pruned.fetch_add(dropped, std::memory_order_relaxed);
			g_stats.pruneNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
		}

		void MakeTables(State& a_state);

		/** @brief A composer pass's share of the scene tree's messages. */
		void TreePass()
		{
			// A waiting cut has a pass of its own coming.
			if (CutsWait() || !g_treeDue.exchange(false, std::memory_order_acq_rel))
				return;
			g_lastPassNs.store(NowNs(), std::memory_order_relaxed);
			if (!TreeLane::Pass([] { return !CutsWait(); })) {
				g_treeDue.store(true, std::memory_order_release);
				WakeWaiting();
			}
		}

		/** @brief After a_cuts cuts: the tree against the index, when it is time. */
		void CheckTree(std::size_t a_cuts)
		{
			if (!g_treeCheck)
				return;
			auto& check = *g_treeCheck;
			const auto before = check.cuts / check.every;
			check.cuts += a_cuts;
			if (check.cuts / check.every == before)
				return;
			const std::scoped_lock edits(check.lock);
			const auto start = NowNs();
			const auto checked = FinishLeavesToCheck();
			if (!g_check)
				(void)RunLeaves(~std::uint64_t{ 0 }, [] { return true; });
			(void)TreeLane::Pass([] { return true; });
			IndexReport report;
			if (const auto tree = TreeLane::Read())
				CompareTree(g_index, *tree, Engine::kMaxParentDepth, TreeLane::FirstCapture(), Engine::EmptyFadeNode(), report);
			const auto differences = report.Differences();
			check.checks.fetch_add(1, std::memory_order_relaxed);
			check.values.fetch_add(report.checked, std::memory_order_relaxed);
			check.differences.fetch_add(differences, std::memory_order_relaxed);
			AddMax(check.early, report.early);
			check.ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
			static std::uint32_t logged = 0;
			if (differences && logged < 50) {
				++logged;
				logger::error("[SimPub] tree check at cut {}: {} values, {} differ{}", check.cuts, report.checked, differences, KindsOf(report));
			}
		}

		/**
		* @brief One composer pass: the tables of the cuts that wait, then a newer kept set is installed or the entries whose records changed
		* since the last drain are composed. The fade-dirty keys stay for the cuts.
		*/
		void ComposerPass()
		{
			// Never destroyed: nothing may release engine objects at the process's end.
			static auto& state = *new State();
			g_woken.store(false, std::memory_order_seq_cst);
			MakeTables(state);
			if (!g_dirtyPending.load(std::memory_order_seq_cst)) {
				TreePass();
				LeavePass();
				PrunePass(state);
				return;
			}
			g_dirtyPending.store(false, std::memory_order_release);
			const auto start = NowNs();
			g_lastPassNs.store(start, std::memory_order_relaxed);
			auto keys = TakeDirty(Drain::Changed);
			auto kept = KeptSlot().load(std::memory_order_acquire);
			std::size_t composedCount = 0;
			if (kept && kept != state.kept) {
				Install(state, std::move(kept), keys);
				g_stats.composerInstalls.fetch_add(1, std::memory_order_relaxed);
			} else if (state.kept && !keys.empty()) {
				composedCount = ComposeKeys(state, keys, state.changed);
			}
			static std::uint64_t passes = 0;
			if (++passes % 256 == 0)
				SweepLights();
			TreePass();
			LeavePass();
			PrunePass(state);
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
			for (std::uint32_t depth = 0; a_object && depth < 64; ++depth, a_object = a_object->parent)
				if (const auto* owner = Engine::Lifetime::ReferenceOf(*a_object))
					return MainOwner(owner, owner->GetFormType());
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
			std::vector<const void*> keys;   // the keys its writers publish it under (KeysOf its NiLight), in g_index.boundKeys tagged
			std::vector<const void*> chain;  // its NiLight's parents: an attach of one of them keys it again
			const void* cell = nullptr;      // its reference's cell: that cell's job writes weather-driven colours inline
		};
		// Lock order: g_index.boundLock before g_lightLock.
		std::mutex g_lightLock;
		ankerl::unordered_dense::map<const void*, LightState> g_lightStates;                  // by BSLight
		std::atomic<std::uint64_t> g_lightReadTracked{ 0 };                                    // free: lights read from their tracked record (not in the step)
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_lightUnder;     // node -> BSLights with it on their NiLight's chain
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> g_lightsByNi;     // NiLight -> its BSLights
		std::atomic<bool> g_lightsChanged{ false };
		// Lights queued since the queues were last applied: their makers may write them after the queue call (Light Placer's bulbs).
		std::vector<const void*> g_lightsFresh;
		// Main thread: the lights of the newest seal. Never destroyed, as above.
		std::shared_ptr<const SceneStep::Lights>& SealedLights()
		{
			static auto* lights = new std::shared_ptr<const SceneStep::Lights>();
			return *lights;
		}

		// A light's entry in g_index.boundKeys: its BSLight with the low bit set, so PublishBounds tells it from a node.
		const void* Tagged(const void* a_light) { return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(a_light) | 1); }
		bool IsTagged(const void* a_entry) { return (reinterpret_cast<std::uintptr_t>(a_entry) & 1) != 0; }
		const void* Untagged(const void* a_entry) { return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(a_entry) & ~std::uintptr_t(1)); }

		void ChangedLight()
		{
			g_lightsChanged.store(true, std::memory_order_release);
		}

		/** @brief a_state's keys and chain out of the indexes. g_index.boundLock (unique) and g_lightLock held. */
		void UnindexLight(const void* a_light, const LightState& a_state)
		{
			for (const void* key : a_state.keys)
				Index::Unlink(g_index.boundKeys, key, Tagged(a_light));
			for (const void* node : a_state.chain)
				Index::Unlink(g_lightUnder, node, a_light);
		}

		/** @brief a_state's keys and chain made from its NiLight now, and indexed. g_index.boundLock (unique) and g_lightLock held. */
		void IndexLight(const void* a_light, LightState& a_state)
		{
			const auto* niLight = a_state.light->light.get();
			KeysOf(*niLight, a_state.keys);
			a_state.chain.clear();
			for (const RE::NiAVObject* at = niLight->parent; at && a_state.chain.size() < Engine::kMaxParentDepth; at = at->parent)
				a_state.chain.push_back(at);
			for (const void* key : a_state.keys)
				g_index.boundKeys[key].push_back(Tagged(a_light));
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
				const std::unique_lock bounds(g_index.boundLock);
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

		/** @brief a_light leaves the table: its references go to the engine lane. g_index.boundLock (unique) and g_lightLock held. */
		void DropLight(ankerl::unordered_dense::map<const void*, LightState>::iterator a_it)
		{
			const void* light = a_it->first;
			UnindexLight(light, a_it->second);
			if (const auto* niLight = a_it->second.light ? a_it->second.light->light.get() : nullptr)
				Index::Unlink(g_lightsByNi, niLight, light);
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(a_it->second.light)));
			g_lightStates.erase(a_it);
		}

		/** @brief SWF_HOOK_REMOVE_LIGHT's POST: the light was queued for removal. */
		void ForgetLight(const void* a_light)
		{
			{
				const std::unique_lock bounds(g_index.boundLock);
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
				const std::unique_lock bounds(g_index.boundLock);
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
				const std::unique_lock bounds(g_index.boundLock);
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

		/** @brief The lights table from the tracked lights. */
		std::shared_ptr<const SceneStep::Lights> MakeLightTable()
		{
			auto lights = std::make_shared<SceneStep::Lights>();
			const std::scoped_lock lock(g_lightLock);
			lights->reserve(g_lightStates.size());
			for (const auto& [light, state] : g_lightStates)
				lights->emplace(light, state.values);
			g_lights.sealed.store(lights->size(), std::memory_order_relaxed);
			g_lights.tables.fetch_add(1, std::memory_order_relaxed);
			return lights;
		}

		/**
		* @brief The seal: a new lights table when a light changed since the last one (no engine reads). Made here and not on the lane, since the
		* main thread reads the lights right after the seal.
		*/
		void SealLights()
		{
			auto& lights = SealedLights();
			if (g_lightsChanged.exchange(false, std::memory_order_acq_rel) || !lights)
				lights = MakeLightTable();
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
			const std::shared_lock lock(g_index.boundLock);
			for (const auto& [key, node] : g_index.boundNodes) {
				NodeValues record;
				if (!node.node || !g_index.nodes.Get(key, record))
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
		* @brief A seal's table: every write before the cut, and any that came since, composed and copied. The last table again when nothing
		* changed.
		*/
		void SealTable(State& a_state)
		{
			const auto start = NowNs();
			auto kept = KeptSlot().load(std::memory_order_acquire);
			g_dirtyPending.store(false, std::memory_order_release);
			auto dirty = TakeDirty(Drain::All);
			const auto drained = NowNs();
			if (kept && kept != a_state.kept)
				Install(a_state, std::move(kept), dirty);
			else if (a_state.kept)
				g_stats.sealComposed.fetch_add(ComposeKeys(a_state, dirty, a_state.changed), std::memory_order_relaxed);
			const auto composed = NowNs();
			auto changed = std::make_shared<std::vector<const void*>>(std::move(a_state.changed).extract());
			a_state.changed.clear();
			const auto* previous = a_state.table.get();
			if (!previous || previous->kept != a_state.kept || !changed->empty() || previous->mainValues) {
				auto table = std::make_shared<SceneTable>();
				if (a_state.kept) {
					// Entries with no record are left out: their rows read live.
					auto values = std::make_shared<std::vector<OtherHalf>>(a_state.values);
					for (std::size_t i = 0; i < a_state.valid.size(); ++i)
						if (!a_state.valid[i])
							(*values)[i].half[3] = std::numeric_limits<float>::quiet_NaN();
					table->values = std::move(values);
				}
				a_state.overlay = nullptr;
				table->kept = a_state.kept;
				g_stats.changed.fetch_add(changed->size(), std::memory_order_relaxed);
				table->changed = std::move(changed);
				table->version = ++a_state.version;
				table->after = previous ? previous->version : 0;
				g_stats.tablesMade.fetch_add(1, std::memory_order_relaxed);
				a_state.table = std::move(table);
			}
			g_stats.sealDirtyNs.fetch_add(drained - start, std::memory_order_relaxed);
			g_stats.sealComposeNs.fetch_add(composed - drained, std::memory_order_relaxed);
			g_stats.sealCopyNs.fetch_add(NowNs() - composed, std::memory_order_relaxed);
		}

		/**
		* @brief A take's table: the player's and projectiles' entries (written on the main thread when decoupled) and the entries under a fade
		* node whose fade changed, composed again into an overlay on the last table. That table again when nothing changed.
		*/
		void TakeTable(State& a_state)
		{
			const auto dirty = TakeDirty(Drain::Fade);
			const auto current = a_state.table;
			if (!current || !current->values || current->kept != a_state.kept || !a_state.kept) {
				// No table of this set yet (it was installed after the last seal): the fade keys wait for the next one.
				a_state.requeue.insert(a_state.requeue.end(), dirty.begin(), dirty.end());
				return;
			}
			std::vector<std::uint32_t> entries;
			EntriesOf(a_state, dirty, entries);
			entries.insert(entries.end(), a_state.mainEntries.begin(), a_state.mainEntries.end());
			std::ranges::sort(entries);
			entries.erase(std::ranges::unique(entries).begin(), entries.end());
			std::vector<Composed> composed;
			ComposeAll(*a_state.kept, entries, composed);
			std::vector<const void*> applied;
			ApplyAll(a_state, entries, composed, applied);
			g_stats.takeComposed.fetch_add(entries.size(), std::memory_order_relaxed);
			// Compared with the last table, not the state: the composer may have applied a value since the seal, which only this
			// table's overlay carries to the readers before the next seal.
			std::vector<const void*> changed;
			std::shared_ptr<SceneTable::MainValues> overlay;
			for (const auto i : entries) {
				OtherHalf value = a_state.values[i];
				if (!a_state.valid[i])
					value.half[3] = std::numeric_limits<float>::quiet_NaN();
				const OtherHalf* shown = &(*current->values)[i];
				if (current->mainValues)
					if (const auto it = current->mainValues->find(i); it != current->mainValues->end())
						shown = &it->second;
				if (std::memcmp(shown, &value, sizeof(value)) == 0)
					continue;
				AddKeys(a_state.kept->entries[i], changed);
				if (!overlay)
					overlay = a_state.overlay ? std::make_shared<SceneTable::MainValues>(*a_state.overlay) : std::make_shared<SceneTable::MainValues>();
				if (std::memcmp(&(*current->values)[i], &value, sizeof(value)) != 0)
					overlay->insert_or_assign(i, value);
				else
					overlay->erase(i);
			}
			if (changed.empty())
				return;
			std::ranges::sort(changed);
			changed.erase(std::ranges::unique(changed).begin(), changed.end());
			auto table = std::make_shared<SceneTable>(*current);
			if (overlay->empty())
				table->mainValues = nullptr;
			else
				table->mainValues = overlay;
			a_state.overlay = std::move(overlay);
			g_stats.mainChanged.fetch_add(changed.size(), std::memory_order_relaxed);
			table->changed = std::make_shared<const std::vector<const void*>>(std::move(changed));
			table->after = current->version;
			table->version = ++a_state.version;
			g_stats.mainTables.fetch_add(1, std::memory_order_relaxed);
			a_state.table = std::move(table);
		}

		// dclf.index_lane, set at install: 1 the main thread goes on after a cut; 0 it waits for the table; more holds each table back this
		// many milliseconds.
		std::uint32_t g_indexLane = 1;

		/** @brief The lane: one table for the cuts that wait. Their steps' readers start from here. */
		void MakeTables(State& a_state)
		{
			std::size_t cuts = 0;
			(void)ShareTable(Cuts(), [&](bool a_seal, const std::vector<Cut>& a_cuts) {
				cuts += a_cuts.size();
				if (a_seal && TreeLane::On())
					TreeLane::NoteSeal();
				g_cutsWaiting.fetch_sub(static_cast<std::uint32_t>(a_cuts.size()), std::memory_order_relaxed);
				if (g_indexLane > 1)
					std::this_thread::sleep_for(std::chrono::milliseconds(g_indexLane));
				const auto start = NowNs();
				a_seal ? SealTable(a_state) : TakeTable(a_state);
				const auto made = NowNs();
				for (const auto& cut : a_cuts) {
					auto& stats = cut.seal ? g_stats.sealCuts : g_stats.takeCuts;
					stats.waitNs.fetch_add(start - cut.sentNs, std::memory_order_relaxed);
					AddMax(stats.waitMaxNs, start - cut.sentNs);
					stats.makeNs.fetch_add(made - start, std::memory_order_relaxed);
					AddMax(stats.makeMaxNs, made - start);
				}
				g_stats.cutsShared.fetch_add(a_cuts.size() - 1, std::memory_order_relaxed);
				AddMax(g_stats.cutsSharedMax, a_cuts.size());
				return a_state.table;
			});
			CheckTree(cuts);
		}

		/**
		* @brief The family's part of a step (Publication::Hooks::take): the lights now, the table once the lane made it. Main thread, at the
		* lane's seal and at the takes between seals. No engine reads, and no wait for the lane.
		*/
		std::shared_ptr<const void> Take(bool a_seal, [[maybe_unused]] std::uint64_t a_step)
		{
			const auto start = NowNs();
			if (a_seal) {
				if (Simulation::Publication::Observes(Family::Scene))
					ObserveBounds();
				const auto observed = NowNs();
				SealLights();
				g_stats.sealObserveNs.fetch_add(observed - start, std::memory_order_relaxed);
				g_stats.sealLightsNs.fetch_add(NowNs() - observed, std::memory_order_relaxed);
			}
			auto step = std::make_shared<SceneStep>();
			step->lights = SealedLights();
			g_cutsWaiting.fetch_add(1, std::memory_order_relaxed);
			Cuts().Push({ a_seal, step, NowNs() });
			// Frame-critical, as the job that waits for the table: the lane's own wakes are Preparation jobs, which can wait behind long ones.
			if (!RenderGraph::Frame::SharedExecutor().DispatchFrameCritical(SceneScheduler::Scope(), "CS.SimPub.Scene cut", [](const auto&) { RunLaneNow(ComposerLane()); }))
				RenderGraph::Fatal("scene publication", "the scene table's cut was refused by the executor");
			if (!g_indexLane) {
				const auto made = std::make_shared<std::binary_semaphore>(0);
				step->table.WhenMade([made](const auto&) { made->release(); });
				made->acquire();
			}
			const auto ns = NowNs() - start;
			(a_seal ? g_stats.seals : g_stats.takes).fetch_add(1, std::memory_order_relaxed);
			(a_seal ? g_stats.sealNs : g_stats.takeNs).fetch_add(ns, std::memory_order_relaxed);
			AddMax(a_seal ? g_stats.sealMaxNs : g_stats.takeMaxNs, ns);
			return step;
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
		std::vector<RE::NiPointer<RE::NiRefObject>> references;
		references.reserve(entries.size());
		for (auto& entry : entries) {
			if (entry.geometry)
				references.emplace_back(std::move(entry.geometry));
			if (entry.listedRoot)
				references.emplace_back(std::move(entry.listedRoot));
		}
		EngineReleases::PushReferences(std::move(references));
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
		if (const auto every = Switches::Number("CS_DCLF_DETACH_CHECK")) {
			g_check = new DetachCheck();
			g_check->every = every > 1 ? every : 0;
		}
		if (!Switches::Value("CS_DCLF_INDEX_LANE").empty())
			g_indexLane = static_cast<std::uint32_t>(Switches::Number("CS_DCLF_INDEX_LANE"));
		if (const auto tree = Switches::Number("CS_DCLF_TREE_INDEX")) {
			if (tree > 1) {
				g_treeCheck = new TreeCheck();
				g_treeCheck->every = static_cast<std::uint64_t>(tree) - 1;
			}
			TreeLane::Install(&MainOwner, &WakeTree);
		}
		if (const auto probe = Switches::Number("CS_DCLF_LEAVE_PROBE"))
			g_probeNs = static_cast<std::uint64_t>(probe) * 1'000'000;
		Simulation::Publication::RegisterFamily(Family::Scene, { .take = &Take, .beforeSeal = nullptr, .stats = &Stats });
		logger::info("[SimPub] scene: the placement rows' other half (sun entry, fade node, forward sort) of FrameValues' kept geometries, kept from DCLF's "
					 "scene events and the writers' publishes, composed on a lane at each seal and take");
	}

	namespace
	{
		/**
		* @brief a_kept's new entries take the records their attach seeded, with no engine read. Each record is stamped with the set, so a
		* detach leaves it to a prune. An entry with a record missing (attached before the publication ran, or its listed root not found at
		* the attach) takes none: its composition fails, so its row is read live at its sample, and the index's geometry key composes it
		* again when an attach seeds it later. Returns the entries adopted; a_missing counts the rest.
		*/
		std::uint32_t AdoptSeeded(Index& a_index, const Kept& a_kept, const Kept* a_previous, std::uint32_t& a_missing)
		{
			const auto version = a_kept.version;
			a_missing = 0;
			std::vector<const Entry*> fresh;
			for (const auto& entry : a_kept.entries) {
				if (!entry.geometry || (a_previous && a_previous->at.contains(EntryKey{ entry.geometry.get(), entry.listedRoot.get() })))
					continue;
				GeometryValues values;
				if (!a_index.geometries.Get(entry.geometry.get(), values) || (entry.listedRoot && !a_index.nodes.Watched(entry.listedRoot.get())) ||
					(values.property && !a_index.properties.Watched(values.property)) || (values.alpha && !a_index.alphas.Watched(values.alpha))) {
					++a_missing;
					continue;
				}
				fresh.push_back(&entry);
			}
			{
				const std::shared_lock lock(a_index.structureLock);
				const auto before = fresh.size();
				std::erase_if(fresh, [&](const Entry* a_entry) { return !a_index.structures.contains(a_entry->geometry.get()); });
				a_missing += static_cast<std::uint32_t>(before - fresh.size());
			}
			// Only the new entries are stamped: the carried ones were by an earlier set, and an installed set's index keeps them from a prune.
			for (const auto* at : fresh) {
				const auto& entry = *at;
				GeometryValues values;
				a_index.geometries.Watch(entry.geometry.get(), version);
				if (a_index.geometries.Get(entry.geometry.get(), values)) {
					if (values.property)
						a_index.properties.Watch(values.property, version);
					if (values.layer)
						a_index.properties.Watch(values.layer, version);
					if (values.alpha)
						a_index.alphas.Watch(values.alpha, version);
					PropertyValues property;
					if (values.property && a_index.properties.Get(values.property, property) && property.fadeNode)
						a_index.nodes.Watch(property.fadeNode, version);
				}
				if (entry.listedRoot)
					a_index.nodes.Watch(entry.listedRoot.get(), version);
			}
			{
				const std::unique_lock lock(a_index.structureLock);
				for (const auto* entry : fresh)
					if (const auto it = a_index.structures.find(entry->geometry.get()); it != a_index.structures.end())
						it->second.kept = (std::max)(it->second.kept, version);
			}
			const std::unique_lock lock(a_index.boundLock);
			for (const auto* entry : fresh)
				if (const auto it = entry->listedRoot ? a_index.boundNodes.find(entry->listedRoot.get()) : a_index.boundNodes.end(); it != a_index.boundNodes.end())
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
		const auto checked = FinishLeavesToCheck();
		ForIndexes([&](Index& a_index) { a_kept.seeded = AdoptSeeded(a_index, a_kept, SeededSet().get(), missing); });
		g_stats.keptUnseeded.fetch_add(missing, std::memory_order_relaxed);
		if (!missing)
			g_stats.setsFromRecords.fetch_add(1, std::memory_order_relaxed);
	}

	std::string ExplainCompose(const void* a_geometry, const void* a_listedRoot)
	{
		std::string out;
		{
			const std::shared_lock lock(g_index.structureLock);
			const auto it = g_index.structures.find(a_geometry);
			out += it == g_index.structures.end() ? "no structure" : fmt::format("structure (world {}, kept {})", it->second.world, it->second.kept);
		}
		GeometryValues geometry;
		if (!g_index.geometries.Get(a_geometry, geometry))
			return out + ", no geometry record (watched " + (g_index.geometries.Watched(a_geometry) ? "yes" : "no") + ")";
		NodeValues root;
		if (a_listedRoot && !g_index.nodes.Get(a_listedRoot, root))
			out += fmt::format(", no listed root record {:p}", a_listedRoot);
		PropertyValues property;
		if (geometry.property && !g_index.properties.Get(geometry.property, property))
			out += ", no property record";
		else if (geometry.property && property.fadeNode && !g_index.nodes.Get(property.fadeNode, root))  // lifetime-ok: CS's record, a key
			out += fmt::format(", no fade node record {:p}", property.fadeNode);                     // lifetime-ok: CS's record, printed
		AlphaValues alpha;
		if (geometry.alpha && !g_index.alphas.Get(geometry.alpha, alpha))
			out += ", no alpha record";
		return out;
	}

	bool ComposeNow(const RE::BSGeometry& a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out)
	{
		if (!SeedsAtAttach())
			return false;
		EntryKeys keys;
		bool composed = false;
		g_index.ForSortPlaces(
			0, 1, [&](std::size_t) -> const void* { return &a_geometry; },
			[&](std::size_t, const Index::SortPlace& a_place) { composed = Compose(&a_geometry, a_listedRoot, a_layer, a_place, a_out, keys); });
		(composed ? g_stats.composedNow : g_stats.composedNowMissing).fetch_add(1, std::memory_order_relaxed);
		return composed;
	}

	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out)
	{
		if (!a_object || !Publishing())
			return ChainState::Unknown;
		{
			const std::shared_lock lock(g_index.structureLock);
			if (const auto it = g_index.structures.find(a_object); it != g_index.structures.end()) {
				const auto& structure = it->second;
				a_out.owner = structure.owners.empty() ? nullptr : structure.owners.front();
				a_out.ownerType = structure.ownerType;
				a_out.ownerID = structure.ownerID;
				Index::StructureKeys(a_object, structure, a_out.keys);
				return ChainState::Known;
			}
		}
		{
			const std::shared_lock lock(g_index.boundLock);
			if (const auto it = g_index.boundNodes.find(a_object); it != g_index.boundNodes.end()) {
				a_out.owner = it->second.owner;
				a_out.ownerType = it->second.ownerType;
				a_out.ownerID = it->second.ownerID;
				a_out.keys = it->second.keys;
				return ChainState::Known;
			}
		}
		Index::LeftObject left;
		if (!g_index.Left(a_object, &left))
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
		if (LoadedCheck::On())
			LoadedCheck::NoteBounds(a_node);
		if (!a_node || !Publishing())
			return;
		const Engine::LiveReads::HookScope hook;
		const std::shared_lock structures(g_index.structureLock);
		const auto take = [&](const void* a_geometry) {
			if (const auto at = g_index.structures.find(a_geometry); at != g_index.structures.end() && WriterMoves(*at))
				TakePlacement(g_index, *at->second.geometry, 0, CarriesPalette(at->second));
		};
		take(a_node);
		if (const auto it = g_index.under.find(a_node); it != g_index.under.end())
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
			auto& shard = g_index.PlacementShardOf(a_geometry);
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
		if (!g_index.Left(a_geometry))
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
			auto& shard = g_index.PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_geometry); it != shard.map.end()) {
				// Its bones were read before the world update too.
				if (!it->second.worldUpdated)
					return ChainState::Pending;
				a_out = it->second.values.palette;
				return ChainState::Known;
			}
		}
		return g_index.Left(a_geometry) ? ChainState::OutOfWorld : ChainState::Unknown;
	}

	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under)
	{
		a_under = false;
		if (!a_geometry || !Publishing())
			return ChainState::Unknown;
		{
			const std::shared_lock lock(g_index.structureLock);
			if (const auto it = g_index.structures.find(a_geometry); it != g_index.structures.end()) {
				a_under = a_geometry == a_node || std::ranges::find(it->second.chain, a_node) != it->second.chain.end();
				return ChainState::Known;
			}
		}
		if (!g_index.Left(a_geometry))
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
			const std::shared_lock lock(g_index.structureLock);
			if (const auto it = g_index.structures.find(a_object); it != g_index.structures.end()) {
				a_out.chain.push_back(a_object);
				take(it->second, 0);
				g_stats.gateGeometries.fetch_add(1, std::memory_order_relaxed);
				return ChainState::Known;
			}
			// A node: the in-world geometries under it share its chain above it, since an attach above it seeds them all again. One that left
			// keeps the chain it left with, so the newest in the world answers. They differ only around a move, so a few are enough.
			if (const auto under = g_index.under.find(a_object); under != g_index.under.end()) {
				constexpr std::size_t kLooked = 64;
				const Structure* newest = nullptr;
				for (std::size_t i = 0; i < (std::min)(under->second.size(), kLooked); ++i)
					if (const auto it = g_index.structures.find(under->second[i]); it != g_index.structures.end())
						if (!newest || std::pair(it->second.world, it->second.ticket) > std::pair(newest->world, newest->ticket))
							newest = &it->second;
				if (newest)
					if (const auto at = std::ranges::find(newest->chain, a_object); at != newest->chain.end()) {
						take(*newest, static_cast<std::size_t>(at - newest->chain.begin()));
						g_stats.gateNodes.fetch_add(1, std::memory_order_relaxed);
						return ChainState::Known;
					}
			}
		}
		if (!g_index.Left(a_object))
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

	void WhenMade(const Simulation::Publication::Step* a_step, TableReader a_reader)
	{
		if (const auto* step = a_step ? a_step->Table<SceneStep>() : nullptr)
			step->table.WhenMade(std::move(a_reader));
		else
			a_reader(nullptr);
	}

	const SceneTable* Read(const std::shared_ptr<const SceneTable>& a_table)
	{
		return Simulation::Publication::Reads(Family::Scene) ? a_table.get() : nullptr;
	}

	const SceneTable* Observed(const std::shared_ptr<const SceneTable>& a_table)
	{
		return Simulation::Publication::Observes(Family::Scene) ? a_table.get() : nullptr;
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
		g_index.nodes.Refresh(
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

	namespace
	{
		/**
		* @brief An update's geometry properties: a swapped-in property or alpha is watched from now, read on the writer's thread where the
		* geometry holds it, and an in-world geometry's use moves to it. The new ones are used before the record names them and the old ones let
		* go after, so a leave at any moment lets go of the ones the record names.
		*/
		void NoteGeometryUpdate(Index& a_index, const SceneCapture::GeometryRecord& a_geometry, std::uint32_t a_fields, std::uint64_t a_seq)
		{
			using GeometryField = SceneCapture::GeometryRecord::Field;
			if (!a_index.geometries.Watched(a_geometry.key))
				return;
			const auto* property = a_fields & GeometryField::kProperty ? static_cast<const RE::BSShaderProperty*>(a_geometry.property) : nullptr;
			const auto* layer = a_fields & GeometryField::kLayer ? static_cast<const RE::BSShaderProperty*>(a_geometry.Layer()) : nullptr;
			const auto* alpha = a_fields & GeometryField::kAlpha ? static_cast<const RE::NiAlphaProperty*>(a_geometry.alpha) : nullptr;
			std::array<const RE::BSShaderProperty*, 2> fresh{};  // not held so far: their fade nodes are watched too
			for (std::size_t i = 0; const auto* at : { property, layer }) {
				if (at && !a_index.properties.Watched(at)) {
					fresh[i] = at;
					g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
				}
				UseProperty(a_index, at, false);
				++i;
			}
			if (alpha && !a_index.alphas.Watched(alpha))
				g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
			UseAlpha(a_index, alpha, false);
			GeometryValues before;
			Records<GeometryValues>::World world;
			const bool written = a_index.geometries.Write(
				a_geometry.key, a_seq, [&](GeometryValues& a_values) {
					before = a_values;
					if (a_fields & GeometryField::kProperty)
						a_values.property = property;
					if (a_fields & GeometryField::kAlpha)
						a_values.alpha = alpha;
					if (a_fields & GeometryField::kLayer)
						a_values.layer = layer;
					return before.property != a_values.property || before.alpha != a_values.alpha || before.layer != a_values.layer;
				},
				false, &world);
			const auto release = [&](auto& a_records, std::uint32_t a_field, const void* a_old, const void* a_new) {
				if (!(a_fields & a_field))
					return;
				if (!written)
					a_records.RemoveUser(a_new);
				else if (world.world)
					a_records.RemoveUser(a_old);
				else
					a_records.RemoveUser(a_new, false);  // out of the world it is watched, not used
			};
			release(a_index.properties, GeometryField::kProperty, before.property, property);
			release(a_index.properties, GeometryField::kLayer, before.layer, layer);
			release(a_index.alphas, GeometryField::kAlpha, before.alpha, alpha);
			const auto& object = *static_cast<const RE::NiAVObject*>(a_geometry.key);
			for (const auto* at : fresh)
				if (at)
					WatchNodeOf(a_index, Engine::Lifetime::FadeNodeOf(object, at), a_geometry.key);
		}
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
			g_index.nodes.Refresh(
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
			ForIndexes([&](Index& a_index) {
				a_index.properties.Write(property->key, seq, [&](PropertyValues& a_values) {
					const auto before = a_values;
					if (fields & PropertyField::kFlags)
						a_values.flags = property->flags;
					if (fields & PropertyField::kFadeNode)
						a_values.fadeNode = property->fadeNode;
					if (fields & (PropertyField::kMaterial | PropertyField::kMaterialAlpha))
						a_values.materialAlpha = property->materialAlpha;
					return std::memcmp(&before, &a_values, sizeof(before)) != 0;
				});
			});
			return;
		}
		if (const auto* alpha = std::get_if<SceneCapture::AlphaRecord>(&a_update.record)) {
			if (fields & SceneCapture::AlphaRecord::kFlags)
				g_index.alphas.Write(alpha->key, seq, [&](AlphaValues& a_values) {
					const bool changed = a_values.flags != alpha->flags;
					a_values.flags = alpha->flags;
					return changed;
				});
			return;
		}
		if (const auto* geometry = std::get_if<SceneCapture::GeometryRecord>(&a_update.record)) {
			if (!(fields & (GeometryField::kProperty | GeometryField::kAlpha | GeometryField::kLayer)))
				return;
			ForIndexes([&](Index& a_index) { NoteGeometryUpdate(a_index, *geometry, fields, seq); });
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
					std::shared_lock lock(g_index.boundLock);
					if (!g_index.boundKeys.contains(node) && (!owner || !g_index.boundKeys.contains(owner)))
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
					ForIndexes([&](Index& a_index) {
						const bool watched = a_index.properties.Write(property, seq, [&](PropertyValues& a_values) {
							const bool changed = a_values.fadeNode != fadeNode;
							a_values.fadeNode = fadeNode;
							return changed;
						});
						// A geometry the engine skipped keeps its old fade node, which may be freed: only a node on its chain is read.
						if (watched && fadeNode && !a_index.nodes.Watched(fadeNode))
							if (const auto* live = Engine::Lifetime::FadeNodeOf(*geometry, property)) {
								g_stats.watchedLate.fetch_add(1, std::memory_order_relaxed);
								WatchNodeOf(a_index, live, geometry);
							}
					});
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
		if (LoadedCheck::On())
			LoadedCheck::NoteShading(a_property);
		if (!a_property || !Publishing())
			return;
		const Engine::LiveReads::HookScope hook;
		g_index.properties.TouchWorld(a_property, [&](PropertyValues& a_values) { a_values.shading = ReadShadingInputs(*a_property); });
	}

	std::optional<GateNode::Kind> GateKindOf(const RE::NiAVObject& a_node)
	{
		static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
		static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
		static const std::uintptr_t multiBound = RE::VTABLE_BSMultiBoundNode[0].address();
		return Engine::VtableIs(&a_node, shared)     ? std::optional(GateNode::Kind::Shared) :
		       Engine::VtableIs(&a_node, room)       ? std::optional(GateNode::Kind::Room) :
		       Engine::VtableIs(&a_node, multiBound) ? std::optional(GateNode::Kind::MultiBound) :
		                                               std::nullopt;
	}

	SeedNode ReadSeedNode(const RE::NiAVObject& a_node)
	{
		SeedNode seed;
		const auto values = ReadNode(a_node);
		std::copy(std::begin(values.bound), std::end(values.bound), seed.bound);
		seed.lodType = values.lodType;
		seed.ignoreFade = values.ignoreFade;
		if (const auto gate = GateOf(a_node)) {
			seed.gate = static_cast<std::uint8_t>(1 + static_cast<std::uint8_t>(gate->kind));
			seed.cullingMode = gate->cullingMode;
			seed.shape = gate->shape;
		}
		return seed;
	}

	ChainState BoundOf(const void* a_node, float (&a_out)[4])
	{
		if (!a_node || !Publishing())
			return ChainState::Unknown;
		NodeValues values;
		if (g_index.nodes.Get(a_node, values) && values.bound[3] >= 0.0f) {
			std::copy(std::begin(values.bound), std::end(values.bound), a_out);
			return ChainState::Known;
		}
		return g_index.Left(a_node) ? ChainState::OutOfWorld : ChainState::Unknown;
	}

	void PublishSkyColour(const RE::NiColor* a_colour)
	{
		if (LoadedCheck::On())
			LoadedCheck::NoteColour(a_colour);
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
		if (!g_index.properties.Get(a_property, values) || !values.shading.read)
			return a_geometry && g_index.Left(a_geometry) ? ChainState::OutOfWorld : ChainState::Unknown;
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
		g_index.properties.Write(a_property, seq, [&](PropertyValues& a_values) {
			const bool changed = a_values.materialAlpha != a_alpha;
			a_values.materialAlpha = a_alpha;
			return changed;
		});
	}

	void PublishBounds(const void* a_key)
	{
		if (LoadedCheck::On())
			LoadedCheck::NoteBounds(a_key);
		if (!a_key || !Publishing())
			return;
		// A write hook: its reads are on the writer's thread.
		const Engine::LiveReads::HookScope hook;
		if (TreeLane::On()) {
			bool known = false;
			{
				const std::shared_lock structures(g_index.structureLock);
				known = g_index.structures.contains(a_key) || g_index.placementKeys.contains(a_key);
			}
			if (!known) {
				const std::shared_lock bounds(g_index.boundLock);
				known = g_index.boundKeys.contains(a_key);
			}
			TreeLane::NotePublish(a_key, known);
		}
		{
			const std::shared_lock structures(g_index.structureLock);
			const auto take = [&](const void* a_geometry) {
				if (const auto at = g_index.structures.find(a_geometry); at != g_index.structures.end() && WriterMoves(*at))
					TakePlacement(g_index, *at->second.geometry, 0, CarriesPalette(at->second));
			};
			take(a_key);
			if (const auto it = g_index.placementKeys.find(a_key); it != g_index.placementKeys.end())
				for (const void* geometry : it->second)
					take(geometry);
		}
		std::shared_lock lock(g_index.boundLock);
		const auto it = g_index.boundKeys.find(a_key);
		if (it == g_index.boundKeys.end())
			return;
		g_stats.boundPublishes.fetch_add(1, std::memory_order_relaxed);
		g_stats.boundsRead.fetch_add(it->second.size(), std::memory_order_relaxed);
		for (const void* node : it->second) {
			if (IsTagged(node)) {
				RefreshLight(Untagged(node));
				continue;
			}
			// Read under the record's lock: of two publishers of one bound, the later reader writes last.
			g_index.nodes.Refresh(node, [&](NodeValues& a_values) {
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

		GeometryValues PointersOf(const RE::BSGeometry& a_geometry)
		{
			const auto& data = a_geometry.GetGeometryRuntimeData();
			return { data.shaderProperty.get(), data.alphaProperty.get(), LayerPropertyOf(a_geometry) };
		}

		/** @brief An attach's end: its geometries' placements, and the counts. */
		void SeedPlacements(Index& a_index, const RE::NiAVObject& a_root, std::span<const void* const> a_geometries, std::uint64_t a_ticket, std::uint64_t a_start)
		{
			{
				// The attach is a write hook: the geometries' transform halves are taken now, and their writers' publishes take them again.
				// A geometry the world update has not placed yet is Pending until the update's hook (NiAVObject::Update's POST,
				// PublishPlacementsUnder) or a writer's publish takes it again.
				const Engine::LiveReads::HookScope hook;
				const std::shared_lock structures(a_index.structureLock);
				ankerl::unordered_dense::map<const RE::NiAVObject*, bool> updated;
				for (const void* key : a_geometries) {
					const auto it = a_index.structures.find(key);
					if (it == a_index.structures.end() || !a_index.Seeds(it->second, a_ticket))
						continue;
					const auto& geometry = *static_cast<const RE::BSGeometry*>(key);
					const bool worldUpdated = WorldUpdated(geometry, a_root, updated);
					if (!worldUpdated)
						g_stats.seedsBeforeUpdate.fetch_add(1, std::memory_order_relaxed);
					TakePlacement(a_index, geometry, a_ticket, CarriesPalette(it->second), worldUpdated);
				}
			}
			Wake();
			const auto ns = NowNs() - a_start;
			g_stats.worldAttaches.fetch_add(1, std::memory_order_relaxed);
			g_stats.worldGeometries.fetch_add(a_geometries.size(), std::memory_order_relaxed);
			g_stats.worldNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_stats.worldMaxNs, ns);
		}

		/** @brief The probe: an attach off the main thread is slow, with its number held open. */
		void ProbeSlowAttach()
		{
			if (g_probeNs && !FrameAnchors::IsMainThread())
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		/** @brief InstallAttach's engine reads, in the attach hook. */
		struct AttachReads
		{
			Index& index;
			std::uint64_t ticket;

			static const RE::NiAVObject& At(const void* a_object) { return *static_cast<const RE::NiAVObject*>(a_object); }
			std::uint64_t Order() const { return NextSeq(); }
			GeometryValues Pointers(const void* a_geometry) const { return PointersOf(static_cast<const RE::BSGeometry&>(At(a_geometry))); }
			bool ReadProperty(const void* a_property, PropertyValues& a_values) const { return ReadPropertyInto(a_property, a_values); }
			bool ReadAlpha(const void* a_alpha, AlphaValues& a_values) const { return ReadAlphaInto(a_alpha, a_values); }
			void Watch(const void* a_node) const { WatchNode(index, &At(a_node), ticket); }
			bool SharedFadeNode(const void* a_node) const { return a_node == Engine::EmptyFadeNode(); }
			Index::GateAt Gate(const void* a_node) const { return GateOf(At(a_node)).value_or(Index::GateAt{}); }
			Index::GeometryRef Reference(const void* a_geometry) const { return Index::GeometryRef(const_cast<RE::BSGeometry*>(static_cast<const RE::BSGeometry*>(&At(a_geometry)))); }
			void Ordinals(const void* a_node, Index::Ordinals& a_out) const { OrdinalsUnder(static_cast<const RE::NiNode&>(At(a_node)), nullptr, a_out); }
			template <class Visit>
			void Above(const void* a_root, Visit&& a_visit) const
			{
				static const REL::Relocation<const RE::NiRTTI*> ordered{ RE::BSOrderedNode::Ni_RTTI };
				static const REL::Relocation<const RE::NiRTTI*> multiBound{ RE::BSMultiBoundNode::Ni_RTTI };
				for (RE::NiAVObject* node = At(a_root).parent; node; node = node->parent) {
					const auto* reference = Engine::Lifetime::ReferenceAtHook(*node);
					const auto type = reference ? reference->GetFormType() : RE::FormType::None;
					const auto* rtti = node->GetRTTI();
					a_visit(AboveNode<IndexTypes>{ node, reference, Engine::Lifetime::ReferenceOf(*node) != nullptr, reference && MainOwner(reference, type), type,
						reference ? reference->GetFormID() : 0, rtti == ordered.get(), node->AsFadeNode() != nullptr, rtti == multiBound.get(), GateOf(*node) });
				}
			}
		};

		/**
		* @brief An in-world attach, on the attaching thread right after the engine's attach: every geometry under a_root gets its records
		* (geometry, properties, alpha, fade node, listed root) and its structure, marked as the world's. The records then follow the writers'
		* events like a kept set's, so a geometry kept later composes from them with no engine read. False, and nothing done, when a_captured
		* cannot be used.
		*/
		bool SeedCaptured(Index& a_index, const RE::NiAVObject& a_root, const SceneCapture::Records& a_captured, std::uint64_t a_ticket)
		{
			static const REL::Relocation<const RE::NiRTTI*> multiBound{ RE::BSMultiBoundNode::Ni_RTTI };
			const auto start = NowNs();
			auto prepared = PrepareAttach<IndexTypes>(a_captured.nodes, multiBound.get(), Engine::kMaxParentDepth, &MainOwner);
			if (!prepared || prepared->root != &a_root)
				return false;
			ProbeSlowAttach();
			const auto geometries = InstallAttach(a_index, *prepared, a_ticket, AttachReads{ a_index, a_ticket });
			if (!geometries.empty())
				SeedPlacements(a_index, a_root, geometries, a_ticket, start);
			a_index.NoteBack(prepared->objects, a_ticket);
			return true;
		}

		/**
		* @brief As SeedCaptured, from a walk of the live graph: for an attach with no capture, and the check's index, so that the check does not
		* depend on the code it checks.
		*/
		void SeedAttached(Index& a_index, const RE::NiAVObject& a_root, std::uint64_t a_ticket)
		{
			const auto start = NowNs();
			std::vector<RE::BSGeometry*> geometries;
			std::vector<const void*> objects, keys;
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				objects.push_back(&a_object);
				if (auto* geometry = a_object.AsGeometry()) {
					geometries.push_back(geometry);
					keys.push_back(geometry);
				}
			});
			a_index.NoteReturning(objects, a_ticket);
			for (const void* node : a_index.BoundInWorld(objects))
				WatchNode(a_index, static_cast<const RE::NiAVObject*>(node), a_ticket);
			if (geometries.empty()) {
				a_index.NoteBack(objects, a_ticket);
				return;
			}
			using Seeded = Records<GeometryValues>::Seeded;
			std::vector<Index::Walked> walked;
			walked.reserve(geometries.size());
			std::vector<const void*> sortNodes;
			for (auto* geometry : geometries) {
				const RE::BSShaderProperty *property = nullptr, *layer = nullptr;
				// Properties and alphas are shared between geometries (a model's copies): each stays the world's while one in-world geometry uses
				// it. The new ones are used before the record names them, and the ones it named let go after.
				auto seeded = Seeded::Outdated;
				while (seeded == Seeded::Outdated) {
					const auto seq = NextSeq();
					const auto values = PointersOf(*geometry);
					property = static_cast<const RE::BSShaderProperty*>(values.property);
					layer = static_cast<const RE::BSShaderProperty*>(values.layer);
					UseProperty(a_index, property, true);
					UseProperty(a_index, layer, true);
					UseAlpha(a_index, static_cast<const RE::NiAlphaProperty*>(values.alpha), true);
					GeometryValues before;
					seeded = a_index.geometries.Seed(geometry, a_ticket, seq, values, before);
					if (seeded != Seeded::Entered) {
						const auto& gone = seeded == Seeded::Again ? before : values;
						a_index.properties.RemoveUser(gone.property);
						a_index.properties.RemoveUser(gone.layer);
						a_index.alphas.RemoveUser(gone.alpha);
					}
					// A new record: a swap since the read found none to write (AttachSeed.h).
					if (seeded == Seeded::Entered && !(PointersOf(*geometry) == values))
						seeded = Seeded::Outdated;
				}
				if (seeded == Seeded::Stale)
					continue;
				// A fade node is read only while it is one of the geometry's parents. Off the chain it is left unwatched: the entry then misses a
				// record, and its row is made at its sample.
				for (const auto* at : { property, layer })
					if (at)
						WatchNode(a_index, Engine::Lifetime::FadeNodeOf(*geometry, at), a_ticket);
				WatchNode(a_index, ListedRootOf(*geometry), a_ticket);
				auto& at = walked.emplace_back();
				at.geometry = geometry;
				at.structure.geometry.reset(geometry);
				WalkChain(*geometry, at.structure);
				at.structure.world = true;
				at.structure.ticket = a_ticket;
				if (at.structure.ordered) {
					WatchNode(a_index, static_cast<const RE::NiAVObject*>(at.structure.ordered), a_ticket);
					sortNodes.push_back(at.structure.ordered);
				}
				for (const auto& [node, index] : at.structure.fadeNodes)
					sortNodes.push_back(node);
			}
			ProbeSlowAttach();
			std::ranges::sort(sortNodes);
			sortNodes.erase(std::ranges::unique(sortNodes).begin(), sortNodes.end());
			Index::SortNodes ordinals(sortNodes.size());
			for (std::size_t i = 0; i < sortNodes.size(); ++i) {
				ordinals[i].first = sortNodes[i];
				OrdinalsUnder(*static_cast<const RE::NiNode*>(sortNodes[i]), nullptr, ordinals[i].second);
			}
			a_index.LinkWalked(walked, ordinals);
			SeedPlacements(a_index, a_root, keys, a_ticket, start);
			a_index.NoteBack(objects, a_ticket);
		}

		// ---- The check's detaches: the live graph walked before the engine's detach, and the subtree taken out at once ----

		/**
		* @brief The chains of the structures under a_child that a_which names, and the ordinals under their sort nodes, from the live graph with
		* a_child already out of its parent.
		*/
		template <class Which>
		void WalkAgain(Index& a_index, const RE::NiAVObject& a_child, Which&& a_which)
		{
			std::vector<const void*> sortNodes;
			std::vector<Index::Walked> walked;
			{
				const std::shared_lock lock(a_index.structureLock);
				const auto name = [&](const void* a_geometry) {
					if (const auto it = a_index.structures.find(a_geometry); it != a_index.structures.end() && a_which(it->second))
						walked.emplace_back().geometry = a_geometry, walked.back().structure.geometry = it->second.geometry;
				};
				name(&a_child);
				if (const auto it = a_index.under.find(&a_child); it != a_index.under.end())
					for (const void* geometry : it->second)
						name(geometry);
			}
			for (auto& [geometry, structure] : walked) {
				WalkChain(*structure.geometry, structure, &a_child);
				if (structure.ordered)
					sortNodes.push_back(structure.ordered);
				for (const auto& [node, index] : structure.fadeNodes)
					sortNodes.push_back(node);
			}
			std::ranges::sort(sortNodes);
			sortNodes.erase(std::ranges::unique(sortNodes).begin(), sortNodes.end());
			Index::SortNodes ordinals(sortNodes.size());
			for (std::size_t i = 0; i < sortNodes.size(); ++i) {
				ordinals[i].first = sortNodes[i];
				OrdinalsUnder(*static_cast<const RE::NiNode*>(sortNodes[i]), &a_child, ordinals[i].second);
			}
			a_index.LinkWalked(walked, ordinals);
		}

		/** @brief The check's side of NoteLeave. */
		void WalkLeave(const RE::NiAVObject& a_root, std::uint64_t a_ticket, std::uint64_t a_now, bool a_cut)
		{
			auto& index = g_check->walked;
			if (a_cut) {
				WalkAgain(index, a_root, [](const Structure& a_structure) { return a_structure.world; });
				index.CutBoundUnder(&a_root);
				return;
			}
			Index::Leaving leaving;
			leaving.root = &a_root;
			// Each object's nearest reference as it leaves, top down: a depth-first walk visits a node's parent last at the depth above it.
			std::vector<const RE::TESObjectREFR*> ownerAt;
			const RE::TESObjectREFR* above = nullptr;
			for (const RE::NiAVObject* at = a_root.parent; at && !above; at = at->parent)
				above = Engine::Lifetime::ReferenceAtHook(*at);
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t a_depth) {
				(a_object.AsGeometry() ? leaving.geometries : leaving.nodes).push_back(&a_object);
				const auto* owner = Engine::Lifetime::ReferenceAtHook(a_object);
				if (!owner)
					owner = a_depth ? ownerAt[a_depth - 1] : above;
				ownerAt.resize(a_depth + 1);
				ownerAt[a_depth] = owner;
				if (index.HeldInWorld(&a_object))
					leaving.left.push_back({ &a_object, { 0, owner, owner ? owner->GetFormType() : RE::FormType::None, owner ? owner->GetFormID() : 0 } });
			});
			index.Leave(leaving, a_ticket, a_now, kToEngineLane);
			WalkAgain(index, a_root, [&](const Structure& a_structure) { return a_structure.ticket == a_ticket; });
		}

		/**
		* @brief a_root leaves its parent (a_cut false: and the world), before the engine's detach. Its subtree is taken out of the index later
		* (LeavePass), so this costs the same for a leaf and for a cell.
		*/
		void NoteLeave(const RE::NiAVObject& a_root, bool a_cut)
		{
			const auto start = NowNs();
			std::unique_lock<std::recursive_mutex> checked;
			if (g_check)
				checked = std::unique_lock(g_check->lock);
			const auto ticket = g_index.NoteLeave(&a_root, start, a_cut, [] { return SceneCapture::NextSequence(); });
			if (a_cut) {
				// The portal judge must not cull it by its old room's gates, so its chains end now. The leave does it again after the attaches
				// that were at work.
				g_index.Cut(&a_root);
				Wake();
			}
			if (g_check)
				WalkLeave(a_root, ticket, start, a_cut);
			WakeLeaves();
			(a_cut ? g_leaves.cuts : g_leaves.noted).fetch_add(1, std::memory_order_relaxed);
			const auto ns = NowNs() - start;
			g_leaves.noteNs.fetch_add(ns, std::memory_order_relaxed);
			AddMax(g_leaves.noteMaxNs, ns);
		}
	}

	void CheckIndex(std::string_view a_why)
	{
		if (!g_check) {
			logger::warn("[SimPub] index check ({}): off, set dclf.detach_check", a_why);
			return;
		}
		const auto checked = FinishLeavesToCheck();
		IndexReport report;
		g_index.Check(report);
		g_index.Compare(g_check->walked, report);
		g_check->checks.fetch_add(1, std::memory_order_relaxed);
		const auto differences = report.Differences();
		if (!differences) {
			logger::info("[SimPub] index check ({}): {} values, none differ; {} left structures keep a reference the engine cleared", a_why, report.checked, report.leftOwners);
			return;
		}
		g_check->differences.fetch_add(differences, std::memory_order_relaxed);
		logger::error("[SimPub] index check ({}): {} values, {} differ{}", a_why, report.checked, differences, KindsOf(report));
	}

	namespace
	{
		/** @brief The check's own comparisons, every so many in-world detaches. */
		void CheckAfterLeave()
		{
			if (!g_check || !g_check->every)
				return;
			const std::scoped_lock lock(g_check->lock);
			if (++g_check->detaches % g_check->every == 0)
				CheckIndex(fmt::format("after {} in-world detaches", g_check->detaches));
		}
	}

	namespace
	{
		/**
		* @brief The primary cull noted an edit under a_parent before this family changed the gates the portal judge reads (GateFactsOf). Noted
		* again now, so a judge that read the old gates in between judges again.
		*/
		void NoteGatesChanged(const RE::NiAVObject* a_parent)
		{
			if (const auto* input = a_parent ? Extensions::MainCullInput() : nullptr; input && input->contribution.structure)
				input->contribution.structure(a_parent);
		}
	}

	namespace
	{
		// The detach this thread is in took a listed child from a parent out of the world.
		thread_local const RE::NiAVObject* t_listedEnters = nullptr;
	}

	void NoteDetaching(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld)
	{
		if (!a_child || !Publishing())
			return;
		const auto edit = TreeEdit();
		// A child in a portal graph's always-render list stays in the world without a parent: the engine draws it from the list.
		const bool listed = AlwaysRender::Listed(a_child);
		if (TreeLane::On()) {
			t_listedEnters = listed && !a_inWorld ? a_child : nullptr;
			// A child in a_parent's array that has another parent keeps that one. The particle manager's masters have none.
			if (const auto* parent = a_child->parent; !parent || parent == a_parent)  // lifetime-ok: in the detach's hook
				TreeLane::Leaving(*a_child, listed && a_inWorld);
		}
		if (listed) {
			if (a_inWorld)
				NoteLeave(*a_child, true);
			NoteGatesChanged(a_parent);
			return;
		}
		// A reference's 3D leaves the world whole, then its subtree is taken apart outside it: those detaches have nothing left to take out. One
		// the index holds in the world all the same leaves now.
		if (!a_inWorld) {
			if (!g_index.HoldsWorld(a_child)) {
				g_leaves.repeats.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			g_leaves.unseen.fetch_add(1, std::memory_order_relaxed);
		}
		NoteLeave(*a_child, false);
		CheckAfterLeave();
	}

	void NoteAttached(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot)
	{
		if (!a_child || !Publishing())
			return;
		const auto edit = TreeEdit();
		RekeyLightsUnder(a_child);
		// BSParticleSystemManager's AttachChild sets no parent, so a master particle system it takes looks out of the world at its attach.
		// It is drawn as the world's, and its detach from the manager is seen in the world, so its attach seeds like one.
		static const REL::Relocation<const RE::NiRTTI*> managerRtti{ RE::BSParticleSystemManager::Ni_RTTI };
		if (!a_inWorld && a_parent && const_cast<RE::NiAVObject*>(a_parent)->GetRTTI() == managerRtti.get())
			a_inWorld = true;
		if (a_inWorld && TreeLane::On()) {
			if (const auto* parent = a_child->parent)  // lifetime-ok: in the attach's hook
				TreeLane::Attached(*a_child, *parent, a_slot, a_ticket, a_captured);
			else
				TreeLane::Attached(*a_child, AlwaysRender::Listed(a_child) ? TreeLane::Root::Listed : TreeLane::Root::Particles, a_ticket, a_captured);
		}
		// A node above may be leaving on another thread, noted but still in the engine's graph.
		if (a_inWorld && g_index.markCount.load(std::memory_order_acquire)) {
			std::vector<const void*> above;
			for (const RE::NiAVObject* at = a_parent; at && above.size() < Engine::kMaxParentDepth; at = at->parent)
				above.push_back(at);
			if (g_index.AnyAway(above)) {
				g_leaves.underLeft.fetch_add(1, std::memory_order_relaxed);
				a_inWorld = false;
			}
		}
		// Out of the world the index keeps what left as it left, until an attach in the world seeds it again.
		if (a_inWorld)
			ForIndexes([&](Index& a_index) {
				// A watched node attached elsewhere (an arrow stuck in an actor) answers to its new parent's references: keyed again, read now.
				RekeyNode(a_index, a_child);
				// The records are seeded here, on the attaching thread, so a geometry's first sample reads no engine.
				if (!a_captured || &a_index != &g_index || !SeedCaptured(a_index, *a_child, *a_captured, a_ticket))
					SeedAttached(a_index, *a_child, a_ticket);
			});
		NoteGatesChanged(a_parent);
	}

	void NoteDetached(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent)
	{
		TreeLane::Left(a_child, a_parent);
		// It came into the world with this detach: the list alone draws it now.
		if (std::exchange(t_listedEnters, nullptr) == &a_child)
			NoteAlwaysRender(a_child, true);
	}

	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed)
	{
		// A root with a parent joins and leaves the world by its child edits: a cell's category nodes, which the list also holds, or a
		// reference whose detach from its room is still queued (NoteDetaching keeps it in the world at that detach).
		if (!SeedsAtAttach() || a_root.parent)  // lifetime-ok: in the list writer's event, which holds the root
			return;
		const auto edit = TreeEdit();
		if (!a_listed) {
			if (TreeLane::On())
				TreeLane::Leaving(a_root, false);
			NoteLeave(a_root, false);
			return;
		}
		const SceneCapture::SequenceHold hold;
		const auto ticket = SceneCapture::NextSequence();
		if (TreeLane::On())
			TreeLane::Attached(a_root, TreeLane::Root::Listed, ticket);
		ForIndexes([&](Index& a_index) { SeedAttached(a_index, a_root, ticket); });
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
			const bool watched = g_index.nodes.Get(fadeNode, kept);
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
		const auto* scene = step ? step->Table<SceneStep>() : nullptr;
		const auto* lights = scene ? scene->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneStep::Lights::const_iterator{};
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
		const auto* scene = step ? step->Table<SceneStep>() : nullptr;
		const auto* lights = scene ? scene->lights.get() : nullptr;
		const auto it = lights ? lights->find(&a_light) : SceneStep::Lights::const_iterator{};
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
		const auto composerInstalls = load(g_stats.composerInstalls), passes = load(g_stats.composerPasses);
		std::string out = fmt::format(
			"{} kept sets handed over ({:.1f} us mean, {:.1f} us max to make and adopt records; {} geometries in the last, {} kept twice, {} entries from their attach's records, {} with a record missing (read live)), "
			"{} seals ({:.1f} us mean, {:.1f} us max on the main thread: {:.1f} us observing, {:.1f} us the lights), their tables: {:.1f} us mean until the lane starts ({:.1f} us max), {:.1f} us mean to make ({:.1f} us max: "
			"{:.1f} us the dirty keys, {:.1f} us composing, {:.1f} us the table); "
			"{} entries composed there, {} kept sets installed ({} between cuts, {:.1f} us mean, {:.1f} us max; {} entries composed), "
			"composer: {} passes ({:.1f} us mean, {:.1f} us max), {} entries composed; {} tables made, {} keys changed, "
			"{} compositions missing a record, {} records pruned ({:.1f} ms, {:.1f} us the longest slice)",
			keptSets, mean(load(g_stats.keptNs), keptSets), load(g_stats.keptMaxNs) / 1000.0, load(g_stats.entries), load(g_stats.duplicates), load(g_stats.seeded), load(g_stats.keptUnseeded), seals,
			mean(load(g_stats.sealNs), seals), load(g_stats.sealMaxNs) / 1000.0, mean(load(g_stats.sealObserveNs), seals), mean(load(g_stats.sealLightsNs), seals),
			mean(load(g_stats.sealCuts.waitNs), seals), load(g_stats.sealCuts.waitMaxNs) / 1000.0, mean(load(g_stats.sealCuts.makeNs), seals), load(g_stats.sealCuts.makeMaxNs) / 1000.0,
			mean(load(g_stats.sealDirtyNs), seals), mean(load(g_stats.sealComposeNs), seals), mean(load(g_stats.sealCopyNs), seals),
			load(g_stats.sealComposed), installs, composerInstalls, mean(load(g_stats.installNs), installs), load(g_stats.installMaxNs) / 1000.0,
			load(g_stats.installComposed), passes, mean(load(g_stats.composerNs), passes),
			load(g_stats.composerMaxNs) / 1000.0, load(g_stats.composerComposed), load(g_stats.tablesMade), load(g_stats.changed), load(g_stats.missing),
			load(g_stats.pruned), load(g_stats.pruneNs) / 1e6, load(g_stats.pruneSliceMaxNs) / 1000.0);
		out += fmt::format("; takes: {} ({:.1f} us mean, {:.1f} us max on the main thread), their tables: {:.1f} us mean until the lane starts ({:.1f} us max), {:.1f} us mean to make ({:.1f} us max); "
						   "{} entries composed again, the player's and projectiles' {}, {} tables made, {} keys changed; {} cuts shared another's table ({} at most)",
			takes, mean(load(g_stats.takeNs), takes), load(g_stats.takeMaxNs) / 1000.0, mean(load(g_stats.takeCuts.waitNs), takes), load(g_stats.takeCuts.waitMaxNs) / 1000.0,
			mean(load(g_stats.takeCuts.makeNs), takes), load(g_stats.takeCuts.makeMaxNs) / 1000.0, load(g_stats.takeComposed),
			load(g_stats.mainEntries), load(g_stats.mainTables), load(g_stats.mainChanged), load(g_stats.cutsShared), load(g_stats.cutsSharedMax));
		out += fmt::format(
			"; events: {} scene updates, {} fade notes ({} off the main thread), {} bound publishes ({} bounds read), {} watched late; records: {} nodes, {} properties, {} alphas, {} geometries",
			load(g_stats.updates), load(g_stats.fadeNotes), load(g_stats.fadeNotesOff), load(g_stats.boundPublishes), load(g_stats.boundsRead),
			load(g_stats.watchedLate), g_index.nodes.Size(), g_index.properties.Size(), g_index.alphas.Size(), g_index.geometries.Size());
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
		for (auto& shard : g_index.placements) {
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
		{
			const auto oldest = g_index.OldestLeave();
			const auto now = NowNs();
			const auto noted = load(g_leaves.noted), cuts = load(g_leaves.cuts);
			out += fmt::format(
				"; leaves: {} detaches from the world and {} of roots a list keeps drawn ({:.2f} us mean, {:.1f} us max on the detaching thread), {} repeats with nothing to take "
				"out, {} the index alone had in the world; {} finished ({} geometries, {} nodes, {:.1f} ms in {} slices, {:.1f} us the longest index lock), {} waiting ({} at most, "
				"{:.1f} ms the oldest, {:.1f} ms at most); {} objects a newer attach had brought back, {} leaves done again after an older attach ({} geometries found only then), "
				"{} attaches under a root that had left, {} writes of a left geometry skipped",
				noted, cuts, mean(load(g_leaves.noteNs), noted + cuts), load(g_leaves.noteMaxNs) / 1000.0, load(g_leaves.repeats), load(g_leaves.unseen), load(g_leaves.finished),
				load(g_leaves.geometries), load(g_leaves.nodes), load(g_leaves.ns) / 1e6, load(g_leaves.slices), load(g_leaves.heldMaxNs) / 1000.0,
				g_index.leaves.load(std::memory_order_relaxed), load(g_leaves.queueMax), oldest && now > oldest ? (now - oldest) / 1e6 : 0.0, load(g_leaves.waitMaxNs) / 1e6,
				load(g_leaves.newer), load(g_leaves.again), load(g_leaves.late), load(g_leaves.underLeft), g_awayWrites.load(std::memory_order_relaxed));
		}
		if (g_check)
			out += fmt::format("; index checks: {}, {} differences", load(g_check->checks), load(g_check->differences));
		out += TreeLane::Stats();
		if (g_treeCheck)
			out += fmt::format("; tree checks: {} ({} values, {:.1f} ms each), {} differences, {} geometries from before the first edit", load(g_treeCheck->checks), load(g_treeCheck->values),
				mean(load(g_treeCheck->ns), load(g_treeCheck->checks)) / 1000.0, load(g_treeCheck->differences), load(g_treeCheck->early));
		if (SeedsAtAttach())
			out += fmt::format(
				"; seeded at in-world attaches: {} attaches ({} geometries, {:.1f} us mean, {:.1f} us max on the attaching thread); "
				"rows composed at their sample from them {} ({} missing a record); kept sets with every new entry from them {}; observe: {} checked, {} differ",
				load(g_stats.worldAttaches), load(g_stats.worldGeometries), mean(load(g_stats.worldNs), load(g_stats.worldAttaches)), load(g_stats.worldMaxNs) / 1000.0,
				load(g_stats.composedNow), load(g_stats.composedNowMissing), load(g_stats.setsFromRecords),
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
