// The engine side of the LOD covers: finds the references that replace a cell's object LOD, and updates the LOD's segments when they are
// drawn or about to detach. The covers change on the main thread, at a cell's attach and detach and at the main tick's idle point. The
// terrain manager's update runs on a job too, which reads them under the terrain manager's lock. Addresses are AE 1.6.1170's.

#include "Features/DrawcallLimitFix/Features/Lod/LodCovers.h"

#include "EnginePorts/MainTick.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeNodeFields.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodCoverComponent.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodEngine.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "Utils/AtomicStats.h"
#include "Utils/Clocks.h"
#include "Utils/VersionedRelocation.h"

#include <Render/Runtime/PushStack.h>
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <iterator>
#include <mutex>
#include <span>
#include <vector>

namespace DCLF::Features::Lod::Covers
{
	namespace
	{
		enum class Kind : std::uint8_t
		{
			Cell,             // an attached cell's references
			LargeReferences,  // the large references of a cell in the large reference grid
			Land,             // an attached cell's land, which stands in for the terrain LOD
		};

		/** @brief A reference kept out of the picture until its cell's LOD goes. */
		struct Held
		{
			RE::NiPointer<RE::NiAVObject> root;  // holder: DCLF.Lod.CoverHolds
			float fadeAmount;
		};

		struct Cover
		{
			std::int32_t x = 0, y = 0;
			Kind kind = Kind::Cell;
			std::uint64_t token = 0;  // its serial number
			std::int64_t openedNs = 0;
			RE::TESObjectCELL* cell = nullptr;  // Kind::Cell and Land. Detach removes the cover before the cell goes.
			bool named = false;                 // its references were handed to the scene
			bool drawn = false;                 // NoteDrawn named it
			bool whole = false;                 // drawn, and its references' fade-in was ended: its LOD hides
			bool holds = false;                 // its references wait, unseen, while its LOD shows
			std::uint32_t listedIn = 0;         // Kind::LargeReferences: the last FollowLargeReferences whose cells had it
			std::int32_t scannedAt = -1;        // the cell's count of references still loading when they were last held
			std::vector<Held> held;
			std::vector<const void*> seen;    // references held once, or whole before the cover opened
			const void* appliedTo = nullptr;  // the loaded LOD block whose segments were last updated with this cover shown
			bool applied = false;             // a block's segments were updated for it, for the statistics
		};

		constexpr std::uint32_t kFadedIn = 1u << 14;  // the fade node flag
		// The fade amount of a held reference. It compares equal to 0, and its sign tells it from the 0 a script writes.
		constexpr float kHeldAmount = -0.0f;

		// The tokens NoteDrawn named, taken under the lock by the next reader (TakeDrawn).
		org::runtime::PushStack<std::uint64_t, org::runtime::QueueTeardown::Leak> drawnTokens;

		// Under the terrain manager's lock.
		std::vector<Cover> covers;
		ankerl::unordered_dense::map<std::uint64_t, std::uint32_t> coverAt;  // by CoverKey
		std::uint64_t serial = 0;
		const RE::TESWorldSpace* largeWorld = nullptr;  // the large reference covers' worldspace, null in an interior

		// For the holder census. Changed under the lock.
		std::atomic<std::uint64_t> heldCount{ 0 };

		// Counted under the lock, taken by the report on the scene lane.
		std::atomic<std::uint64_t> opened{ 0 }, drawn{ 0 }, detached{ 0 }, segmentUpdates{ 0 }, sumUs{ 0 }, maxUs{ 0 };

		// BGSLargeRefData keeps, after its three maps and under its lock, each cell it loaded: when its LOD may hide, ~0 while references are loading.
		struct LargeCellState
		{
			std::uint32_t hideTime, pending;
		};

		template <class T>
		bool BlockLoaded(const T* a_handle)
		{
			return a_handle && HandleLoaded(a_handle->flags) && a_handle->block;
		}

		/** @brief The node with segmented object LOD over a cell, or null. Its four children are one array of nodes. */
		RE::BGSTerrainNode* SegmentedNode(const RE::BGSTerrainManager* a_manager, std::int32_t a_x, std::int32_t a_y)
		{
			auto* node = a_manager ? a_manager->rootNode : nullptr;
			while (node) {
				const auto level = static_cast<std::int32_t>(node->GetLODLevel());
				if (a_x < node->baseCellX || a_y < node->baseCellY || a_x >= node->baseCellX + level || a_y >= node->baseCellY + level)
					return nullptr;
				if (level <= static_cast<std::int32_t>(a_manager->segmentedBlockLevel))
					return level == static_cast<std::int32_t>(a_manager->segmentedBlockLevel) ? node : nullptr;
				auto* children = reinterpret_cast<RE::BGSTerrainNode*>(node->children);  // lifetime-ok: the quadtree lives as long as its manager
				if (!children)
					return nullptr;
				node = nullptr;
				for (std::uint32_t i = 0; i < 4 && !node; ++i) {
					auto& child = children[i];
					const auto size = static_cast<std::int32_t>(child.GetLODLevel());
					if (a_x >= child.baseCellX && a_y >= child.baseCellY && a_x < child.baseCellX + size && a_y < child.baseCellY + size)
						node = &child;
				}
			}
			return nullptr;
		}

		const void* SegmentedBlock(const RE::BGSTerrainNode* a_node)
		{
			return a_node && BlockLoaded(a_node->objects) ? a_node->objects->block : nullptr;
		}

		/** @brief Whether the block has LOD objects for the cell: triangles in the cell's segment of one of its shapes. */
		bool HasLodObjects(const RE::BGSTerrainNode* a_node, std::int32_t a_x, std::int32_t a_y)
		{
			if (!SegmentedBlock(a_node) || !a_node->objects->block->node)
				return false;
			const auto segment = static_cast<std::uint32_t>((a_x - a_node->baseCellX) * static_cast<std::int32_t>(a_node->GetLODLevel()) + (a_y - a_node->baseCellY));
			for (const auto& child : a_node->objects->block->node->GetChildren()) {
				auto* holder = child ? child->AsNode() : nullptr;
				auto* object = holder && !holder->GetChildren().empty() ? holder->GetChildren()[0].get() : nullptr;
				auto* geometry = object ? object->AsGeometry() : nullptr;
				if (!geometry || geometry->GetType().get() != RE::BSGeometry::Type::kSubIndexTriShape)
					continue;
				const auto& data = static_cast<RE::BSSubIndexTriShape*>(geometry)->GetSubIndexedTrishapeRuntimeData();  // lifetime-ok: its holder in the block's node holds it
				if (data.segmentData && segment < data.numSegments && data.segmentData[segment].unkTriCount)
					return true;
			}
			return false;
		}

		/** @brief Has the manager's next update hide the billboards of a cell's trees that are drawn. */
		void UpdateTreeBillboards(RE::BGSTerrainManager* a_manager, RE::TESObjectCELL* a_cell)
		{
			using Mark = void(RE::BGSTerrainManager*, RE::TESObjectCELL*);
			static const REL::Relocation<Mark> mark{ RELOCATION_ID(31024, 31810) };
			mark(a_manager, a_cell);
		}

		void UpdateSegments(RE::BGSTerrainNode* a_node)
		{
			using Update = void(RE::BGSTerrainNode*);
			static const REL::Relocation<Update> update{ Util::VersionedRelocation::ResolveID(31060, 31847, 523589) };
			update(a_node);
			segmentUpdates.fetch_add(1, std::memory_order_relaxed);
			// The segment writes themselves wake nothing.
			Extensions::WakeComponents();
		}

		/** @brief Whether the reference is one that object LOD stands for: the flag is on it or on its base, or its base is a tree. */
		bool HasDistantLod(const RE::TESObjectREFR& a_reference)
		{
			constexpr std::uint32_t kDistantLod = 1u << 15;
			const auto* base = a_reference.GetBaseObject();
			return ((a_reference.formFlags | (base ? base->formFlags : 0u)) & kDistantLod) || (base && base->Is(RE::FormType::Tree));
		}

		bool Replaces(const RE::TESObjectREFR* a_reference)
		{
			return a_reference && !a_reference->IsDisabled() && !a_reference->IsDeleted() && HasDistantLod(*a_reference);
		}

		void AddRoot(const RE::TESObjectREFR& a_reference, std::vector<RE::NiPointer<RE::NiAVObject>>& a_roots)
		{
			if (auto* object = a_reference.Get3D(); object && object->parent && !object->GetFlags().any(RE::NiAVObject::Flag::kHidden))  // lifetime-ok: the main thread, which detaches references
				a_roots.emplace_back(object);
		}

		std::vector<RE::NiPointer<RE::NiAVObject>> CollectCell(RE::TESObjectCELL& a_cell)
		{
			std::vector<RE::NiPointer<RE::NiAVObject>> roots;
			a_cell.ForEachReference([&](RE::TESObjectREFR* a_reference) {
				if (Replaces(a_reference))
					AddRoot(*a_reference, roots);
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return roots;
		}

		/** @brief The engine's list of a cell's large references, whose first entry is the count of the rest. Empty without one. */
		std::span<const std::uint32_t> LargeReferencesOf(const RE::TESWorldSpace& a_world, std::int32_t a_x, std::int32_t a_y)
		{
			const auto& cells = a_world.largeRefData.cellFormIDMapFiltered;
			const auto it = cells.find(RE::CellID(static_cast<std::int16_t>(a_y), static_cast<std::int16_t>(a_x)));
			if (it == cells.end() || !it->second)
				return {};
			return { it->second + 1, it->second[0] };
		}

		/**
		 * @brief Whether the engine took a reference out of a cell's list of large references. It does so for one whose last plugin has no
		 * master flag (TESObjectREFR::InitItemImpl), and never loads it as a large reference. The removal zeroes the list's last entry but
		 * leaves the count, so the cell's load waits for form 0 forever and its LOD stays beside the references that do load. LOD made for
		 * all of the cell's large references can be the only thing that shows the removed one, which can be a whole building.
		 */
		bool HasUnresolvedLarge(const RE::TESWorldSpace& a_world, std::int32_t a_x, std::int32_t a_y)
		{
			return std::ranges::contains(LargeReferencesOf(a_world, a_x, a_y), 0u);
		}

		/**
		 * @brief The shown large references of a cell that object LOD stands for. Returns whether they are all there.
		 * The engine's own count of the ones still loading can stay above 0 long after the last one is shown, so it only decides for a cell
		 * that has none with LOD (a_engineLoaded).
		 */
		bool CollectLarge(RE::TESWorldSpace& a_world, std::int32_t a_x, std::int32_t a_y, bool a_engineLoaded, std::vector<RE::NiPointer<RE::NiAVObject>>& a_roots)
		{
			std::size_t wanted = 0;
			for (const std::uint32_t id : LargeReferencesOf(a_world, a_x, a_y)) {
				auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
				if (!Replaces(reference))
					continue;
				++wanted;
				AddRoot(*reference, a_roots);
			}
			return wanted ? a_roots.size() == wanted : a_engineLoaded;
		}

		/**
		 * @brief Ends the references' fade-in, which the engine runs over their LOD. Here they become whole in the game update that hides
		 * the LOD, so one publication carries both.
		 */
		void EndFadeIn(std::span<const RE::NiPointer<RE::NiAVObject>> a_roots)
		{
			const auto* api = SceneWriter::Api();
			for (const auto& root : a_roots) {
				auto* fade = root->AsFadeNode();
				if (!fade || fade->GetRuntimeData().currentFade >= fade->GetFadeAmount())
					continue;
				// Faded in is at the alpha a script gave the object, usually 1. The update ramps toward it from its last step.
				fade->GetRuntimeData().currentFade = fade->GetFadeAmount();
				*reinterpret_cast<float*>(reinterpret_cast<std::byte*>(fade) + Fades::FadeNodeField::kAmountFade) = fade->GetFadeAmount();
				std::atomic_ref(reinterpret_cast<std::uint32_t&>(fade->GetFlags())).fetch_or(kFadedIn, std::memory_order_relaxed);
				api->NotifyWritten(fade, SWF_FIELD_FADE);
			}
		}

		/**
		 * @brief Keeps references that were not seen before out of the picture: a reference at fade amount 0 gets ready to draw, but is
		 * not drawn. ReleaseHeld brings them in together.
		 */
		void Hold(Cover& a_cover, std::span<const RE::NiPointer<RE::NiAVObject>> a_roots)
		{
			for (const auto& root : a_roots) {
				if (std::ranges::find(a_cover.seen, root.get()) != a_cover.seen.end())
					continue;
				a_cover.seen.push_back(root.get());
				auto* fade = root->AsFadeNode();
				if (!fade || !(fade->GetFadeAmount() > 0.0f))
					continue;  // no fade root, or a cover of the other kind holds it
				a_cover.held.push_back({ root, fade->GetFadeAmount() });
				heldCount.fetch_add(1, std::memory_order_relaxed);
				fade->GetFadeAmount() = kHeldAmount;
				SceneWriter::Api()->NotifyWritten(fade, SWF_FIELD_FADE);
			}
		}

		/** @brief Whether another cover still keeps one of the references out of the picture. Each is held by the cover that saw it first. */
		bool HeldByAnother(const Cover& a_cover, std::span<const RE::NiPointer<RE::NiAVObject>> a_roots)
		{
			return std::ranges::any_of(a_roots, [&](const auto& a_root) {
				auto* fade = a_root->AsFadeNode();
				if (!fade || std::bit_cast<std::uint32_t>(fade->GetFadeAmount()) != std::bit_cast<std::uint32_t>(kHeldAmount))
					return false;
				return std::ranges::any_of(covers, [&](const Cover& a_other) { return &a_other != &a_cover && std::ranges::contains(a_other.held, a_root, &Held::root); });
			});
		}

		void ReleaseHeld(Cover& a_cover)
		{
			for (const auto& held : a_cover.held) {
				auto* fade = held.root->AsFadeNode();
				if (std::bit_cast<std::uint32_t>(fade->GetFadeAmount()) != std::bit_cast<std::uint32_t>(kHeldAmount))
					continue;  // a script gave it another alpha meanwhile
				// The fade went on unseen. It starts over, or EndFadeIn ends it.
				fade->GetFadeAmount() = held.fadeAmount;
				fade->GetRuntimeData().currentFade = 0.0f;
				std::atomic_ref(reinterpret_cast<std::uint32_t&>(fade->GetFlags())).fetch_and(~kFadedIn, std::memory_order_relaxed);
				SceneWriter::Api()->NotifyWritten(fade, SWF_FIELD_FADE);
			}
			// The references go through the engine release lane: their last release may run the engine's destructors.
			std::vector<RE::NiPointer<RE::NiRefObject>> references;
			references.reserve(a_cover.held.size());
			for (auto& held : a_cover.held)
				references.emplace_back(std::move(held.root));
			heldCount.fetch_sub(references.size(), std::memory_order_relaxed);
			a_cover.held.clear();
			a_cover.holds = false;
			if (!references.empty())
				Snapshot::Retire::ReleaseAll(std::move(references));
		}

		// Cell coordinates fit 16 bits, as in RE::CellID.
		std::uint64_t CoverKey(Kind a_kind, std::int32_t a_x, std::int32_t a_y)
		{
			return std::uint64_t(a_kind) << 32 | std::uint32_t(static_cast<std::uint16_t>(a_x)) << 16 | static_cast<std::uint16_t>(a_y);
		}

		Cover* Find(Kind a_kind, std::int32_t a_x, std::int32_t a_y)
		{
			const auto it = coverAt.find(CoverKey(a_kind, a_x, a_y));
			return it != coverAt.end() ? &covers[it->second] : nullptr;
		}

		/**
		 * @brief Shows the cell's large references whose LOD is hidden already, for a cell cover that holds. One can come after its cover was
		 * drawn, for example when a script enables it. Held with the rest of the cell it would be missing, LOD and all.
		 */
		void ShowLateLarge(Cover& a_cover)
		{
			const auto* large = Find(Kind::LargeReferences, a_cover.x, a_cover.y);
			const auto* manager = RE::BGSTerrainManager::GetActiveManager();
			if (!large || !large->whole || !largeWorld || !manager || manager->worldSpace != largeWorld)
				return;
			std::vector<RE::NiPointer<RE::NiAVObject>> roots;
			CollectLarge(*manager->worldSpace, a_cover.x, a_cover.y, true, roots);
			std::erase_if(roots, [&](const auto& a_root) { return std::ranges::contains(a_cover.seen, a_root.get()); });
			EndFadeIn(roots);
			for (const auto& root : roots)
				a_cover.seen.push_back(root.get());
		}

		/** @brief Marks the covers drawn since the last call. Under the lock, before a read of Cover::drawn. */
		void TakeDrawn()
		{
			drawnTokens.Drain([](std::uint64_t a_token) {
				// One that closed since has no cover.
				if (const auto cover = std::ranges::find(covers, a_token, &Cover::token); cover != covers.end())
					cover->drawn = true;
			});
		}

		Cover* Open(Kind a_kind, std::int32_t a_x, std::int32_t a_y, RE::TESObjectCELL* a_cell)
		{
			if (auto* cover = Find(a_kind, a_x, a_y))
				return cover;
			coverAt.emplace(CoverKey(a_kind, a_x, a_y), static_cast<std::uint32_t>(covers.size()));
			auto& cover = covers.emplace_back();
			cover.x = a_x;
			cover.y = a_y;
			cover.kind = a_kind;
			cover.cell = a_cell;
			cover.token = ++serial;
			cover.openedNs = Util::ClockNs();
			// While a load screen is up nobody sees the change, and the player's own surroundings should not wait for all of it.
			cover.holds = a_kind != Kind::Land && !LoadScreenUp() && HasLodObjects(SegmentedNode(RE::BGSTerrainManager::GetActiveManager(), a_x, a_y), a_x, a_y);
			opened.fetch_add(1, std::memory_order_relaxed);
			return &cover;
		}

		/** @brief Hands the cover's references to the scene, after their attaches on this thread's stack. */
		void Name(Cover& a_cover, std::span<const RE::NiPointer<RE::NiAVObject>> a_roots)
		{
			std::vector<RE::NiAVObject*> roots;
			roots.reserve(a_roots.size());
			for (const auto& root : a_roots)
				roots.push_back(root.get());
			a_cover.named = true;
			Extensions::PushStacked(coverChannel, a_cover.token, roots, {});
		}

		void NameLand(RE::TESObjectCELL& a_cell, std::int32_t a_x, std::int32_t a_y)
		{
			const auto* land = a_cell.GetRuntimeData().cellLand;
			if (!land || !land->loadedData || Find(Kind::Land, a_x, a_y))
				return;
			std::vector<RE::NiAVObject*> meshes;
			for (auto* mesh : land->loadedData->mesh)
				if (mesh)
					meshes.push_back(mesh);
			auto* cover = Open(Kind::Land, a_x, a_y, &a_cell);
			cover->named = true;
			Extensions::PushStacked(coverChannel, cover->token, meshes, {});
		}

		/** @brief Removes the cover and moves the last one to its place. The caller updates the segments, which then show the cell's LOD. */
		void Close(Cover& a_cover)
		{
			// While the cell still waits its LOD shows, so what the large references' cover held waits with the cell.
			if (auto* cell = a_cover.kind == Kind::LargeReferences ? Find(Kind::Cell, a_cover.x, a_cover.y) : nullptr; cell && cell->holds) {
				std::ranges::move(a_cover.held, std::back_inserter(cell->held));
				a_cover.held.clear();
			}
			ReleaseHeld(a_cover);
			// The scene stops waiting for references that may never come now.
			if (a_cover.named)
				Extensions::PushStacked(coverChannel, a_cover.token | kClosedCover, {}, {});
			detached.fetch_add(1, std::memory_order_relaxed);
			coverAt.erase(CoverKey(a_cover.kind, a_cover.x, a_cover.y));
			if (&a_cover != &covers.back()) {
				a_cover = std::move(covers.back());
				coverAt[CoverKey(a_cover.kind, a_cover.x, a_cover.y)] = static_cast<std::uint32_t>(&a_cover - covers.data());
			}
			covers.pop_back();
		}

		bool Followed(const RE::TESObjectCELL& a_cell)
		{
			constexpr std::uint32_t kPersistent = 1u << 13;
			return a_cell.IsExteriorCell() && !(a_cell.formFlags & kPersistent);
		}

		bool Loaded(const RE::TESObjectCELL& a_cell)
		{
			const auto* loaded = a_cell.GetRuntimeData().loadedData;
			// The distant count leaves out trees, whose forms do not carry the flag.
			return loaded && loaded->queuedDistantRefCount <= 0 && loaded->queuedRefCount <= 0;
		}

		struct CellFinishAttach
		{
			static void thunk(RE::TESObjectCELL* a_cell, bool a_flag)
			{
				// The attach fades every reference in from nothing, also large references that are drawn already and whose LOD is hidden.
				auto shown = Followed(*a_cell) ? CollectCell(*a_cell) : std::vector<RE::NiPointer<RE::NiAVObject>>{};
				std::erase_if(shown, [](const auto& a_root) {
					const auto* fade = a_root->AsFadeNode();
					return !fade || !(fade->GetFadeAmount() > 0.0f) || fade->GetRuntimeData().currentFade < fade->GetFadeAmount();
				});
				func(a_cell, a_flag);
				EndFadeIn(shown);
				if (!Followed(*a_cell) || a_cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached)
					return;
				const auto* at = a_cell->GetCoordinates();
				if (!at)
					return;
				// Outside the terrain lock: the walk takes the cell's.
				const auto roots = CollectCell(*a_cell);
				TerrainLock lock;
				NameLand(*a_cell, at->cellX, at->cellY);
				auto* cover = Open(Kind::Cell, at->cellX, at->cellY, a_cell);
				if (cover->holds) {
					for (const auto& root : shown)
						cover->seen.push_back(root.get());
					ShowLateLarge(*cover);
					Hold(*cover, roots);
				}
				if (!cover->named && Loaded(*a_cell))
					Name(*cover, roots);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Before the engine detaches a cell: its LOD shows first, in the same pass at the latest. */
		struct CellDetach
		{
			static void thunk(RE::TESObjectCELL* a_cell, bool a_flag)
			{
				if (Followed(*a_cell))
					if (const auto* at = a_cell->GetCoordinates()) {
						TerrainLock lock;
						bool closed = false;
						// The detach hides the cell's large references too, until the large reference grid claims them again.
						for (const auto kind : { Kind::Land, Kind::Cell, Kind::LargeReferences })
							if (auto* cover = Find(kind, at->cellX, at->cellY)) {
								Close(*cover);
								closed |= kind != Kind::Land;
							}
						if (closed)
							if (auto* node = SegmentedNode(RE::BGSTerrainManager::GetActiveManager(), at->cellX, at->cellY); SegmentedBlock(node))
								UpdateSegments(node);
					}
				func(a_cell, a_flag);
				// FollowKeptCells can have opened one between the two, and a cover may not outlive its cell.
				if (Followed(*a_cell)) {
					TerrainLock lock;
					for (auto it = std::ranges::find(covers, a_cell, &Cover::cell); it != covers.end(); it = std::ranges::find(covers, a_cell, &Cover::cell))
						Close(*it);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The world ended, and the cells that stay attached through the load have no covers yet. Under the terrain lock.
		bool keptCellsUnfollowed = false;

		/**
		 * @brief After a load, opens the covers of the cells the engine kept. A save loaded near the player's place keeps the grid's cells
		 * attached, so CellFinishAttach does not run for them, while the world's end closed their covers. Without one, a cell's LOD never
		 * hides and is drawn over it.
		 */
		void FollowKeptCells()
		{
			{
				TerrainLock lock;
				if (!keptCellsUnfollowed || LoadScreenUp())
					return;
				keptCellsUnfollowed = false;
			}
			const auto* tes = RE::TES::GetSingleton();  // engine-read: the main tick, on the thread that moves the grid
			const auto* grid = tes && !tes->interiorCell ? tes->gridCells : nullptr;
			if (!grid)
				return;
			for (std::uint32_t x = 0; x < grid->length; ++x)
				for (std::uint32_t y = 0; y < grid->length; ++y) {
					auto* cell = grid->GetCell(x, y);
					const auto* at = cell && Followed(*cell) ? cell->GetCoordinates() : nullptr;
					if (!at)
						continue;
					const auto roots = CollectCell(*cell);
					TerrainLock lock;
					if (cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached || Find(Kind::Cell, at->cellX, at->cellY))
						continue;
					NameLand(*cell, at->cellX, at->cellY);
					auto* cover = Open(Kind::Cell, at->cellX, at->cellY, cell);
					cover->holds = false;  // its references are shown already
					if (Loaded(*cell))
						Name(*cover, roots);
				}
		}

		/** @brief TESObjectCELL::IsLODHideTimeReached: asked by the segment update alone, for an attached cell. */
		struct CellHideTimeReached
		{
			static bool thunk(RE::TESObjectCELL* a_cell)
			{
				const auto* at = a_cell->GetCoordinates();
				TerrainLock lock;
				const auto* cover = at ? Find(Kind::Cell, at->cellX, at->cellY) : nullptr;
				return cover && cover->whole;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BGSLargeRefData::IsCellLoaded: asked by the segment update alone. */
		struct LargeCellLoaded
		{
			static bool thunk(RE::BGSLargeRefData*, std::int32_t a_x, std::int32_t a_y)
			{
				TerrainLock lock;
				const auto* cover = Find(Kind::LargeReferences, a_x, a_y);
				return cover && cover->whole;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief Closes the large reference covers when the player left their worldspace, also for an interior. The engine unloads those
		 * references, and the next worldspace, or the same one on the way back, loads its own at the same coordinates.
		 */
		void LeaveLargeWorld(const RE::BGSTerrainManager* a_manager, const RE::TESWorldSpace* a_world)
		{
			TerrainLock lock;
			if (largeWorld == a_world)
				return;
			const bool sameManager = a_manager && a_manager->worldSpace == largeWorld;
			largeWorld = a_world;
			for (std::size_t i = covers.size(); i-- > 0;) {
				if (covers[i].kind != Kind::LargeReferences)
					continue;
				const auto x = covers[i].x, y = covers[i].y;
				Close(covers[i]);
				if (auto* node = sameManager ? SegmentedNode(a_manager, x, y) : nullptr; SegmentedBlock(node))
					UpdateSegments(node);
			}
		}

		/** @brief Opens and closes the large reference covers by the engine's own record of the cells it loaded. */
		void FollowLargeReferences(RE::BGSTerrainManager& a_manager)
		{
			auto& data = *a_manager.worldSpace;
			struct LargeCell
			{
				std::int32_t x, y;
				bool engineLoaded;
			};
			std::vector<LargeCell> loaded;
			{
				RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(&data.unk2E0));  // lifetime-ok: a member of the live worldspace
				for (const auto& [id, state] : reinterpret_cast<const RE::BSTHashMap<RE::CellID, LargeCellState>&>(data.unk318))
					loaded.push_back({ id.x, id.y, state.hideTime != ~0u });
			}
			static std::uint32_t pass = 0;  // under the terrain lock
			++pass;
			for (const auto& cell : loaded)
				if (auto* cover = Find(Kind::LargeReferences, cell.x, cell.y))
					cover->listedIn = pass;
			for (std::size_t i = covers.size(); i-- > 0;) {
				if (covers[i].kind != Kind::LargeReferences || covers[i].listedIn == pass)
					continue;
				const auto x = covers[i].x, y = covers[i].y;
				Close(covers[i]);
				if (auto* node = SegmentedNode(&a_manager, x, y); SegmentedBlock(node))
					UpdateSegments(node);
			}
			for (const auto& [x, y, engineLoaded] : loaded)
				if (auto* cover = Open(Kind::LargeReferences, x, y, nullptr); !cover->named) {
					// The attached cell hid its LOD already.
					if (const auto* cell = Find(Kind::Cell, x, y); cell && cell->whole)
						cover->holds = false;
					// Its LOD stays, so its references must not wait for the LOD to go.
					if (HasUnresolvedLarge(data, x, y)) {
						cover->holds = false;
						continue;
					}
					std::vector<RE::NiPointer<RE::NiAVObject>> roots;
					const bool all = CollectLarge(data, x, y, engineLoaded, roots);
					if (cover->holds)
						Hold(*cover, roots);
					if (all)
						Name(*cover, roots);
				}
		}

		/** @brief Ends the fade-in of the covers drawn since the last update. Their LOD hides after it, in the same update. */
		void ShowDrawnCovers(RE::BGSTerrainManager& a_manager)
		{
			std::vector<RE::TESObjectCELL*> cells;
			{
				TerrainLock lock;
				TakeDrawn();
				for (auto& cover : covers) {
					if (cover.kind == Kind::Land || cover.whole)
						continue;
					if (!cover.drawn) {
						// Around the player the full objects show as soon as each can be drawn.
						if (const auto* tes = RE::TES::GetSingleton(); cover.holds && tes && tes->currentGridX == cover.x && tes->currentGridY == cover.y)
							ReleaseHeld(cover);
						continue;
					}
					std::vector<RE::NiPointer<RE::NiAVObject>> large;
					if (cover.kind == Kind::LargeReferences) {
						CollectLarge(*a_manager.worldSpace, cover.x, cover.y, true, large);
						// The cell's cover can hold some of them, and lets go once the cell's LOD hides. The large references' LOD stays until then.
						if (HeldByAnother(cover, large))
							continue;
					}
					cover.whole = true;
					ReleaseHeld(cover);
					if (cover.kind == Kind::Cell) {
						cells.push_back(cover.cell);
						// The cell's LOD hides now, so its large references can't wait any longer for the ones that are not there.
						if (auto* largeCover = Find(Kind::LargeReferences, cover.x, cover.y))
							ReleaseHeld(*largeCover);
					} else {
						EndFadeIn(large);
					}
				}
			}
			// Outside the lock: the walk takes the cell's.
			for (auto* cell : cells) {
				EndFadeIn(CollectCell(*cell));
				UpdateTreeBillboards(&a_manager, cell);
			}
		}

		/**
		 * @brief The position to choose LOD levels from. Any thread that runs the terrain manager's update.
		 *
		 * In the free camera (tfc) the engine updates the terrain manager from two places: PlayerCharacter's free camera update passes
		 * the camera's position, and the "Partial Terrain Manager Update" job passes PlayerCamera's cached one, which stays where the
		 * camera was when tfc began. Far from there the two want different levels, so each update undoes the other's block swaps, for
		 * as long as the camera is away. The job gets the free camera's position instead.
		 */
		RE::NiPoint3 LodEye(const RE::NiPoint3& a_eye, std::uint32_t a_type)
		{
			static std::optional<RE::NiPoint3> freeEye;  // under the terrain lock
			const auto* camera = RE::PlayerCamera::GetSingleton();
			const bool free = camera && camera->IsInFreeCameraMode();
			TerrainLock lock;
			if (!free)
				freeEye.reset();
			else if (a_type & 1)  // a whole update; the job's partial one has no bits set
				freeEye = a_eye;
			else if (a_type == 0 && freeEye)
				return *freeEye;
			return a_eye;
		}

		/** @brief The terrain manager's update: on a job each game update, and on the main thread for a grid move. */
		struct TerrainUpdate
		{
			static void thunk(RE::BGSTerrainManager* a_manager, const RE::NiPoint3* a_eye, const std::uint32_t* a_type)
			{
				const auto eye = LodEye(*a_eye, *a_type);
				func(a_manager, &eye, a_type);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief For the covers whose references were still loading when their cell attached. */
		void FollowLateCells()
		{
			// Collected outside the lock, since the walk takes the cell's.
			std::vector<RE::TESObjectCELL*> late;
			{
				TerrainLock lock;
				for (auto& cover : covers) {
					const auto* loaded = cover.kind == Kind::Cell && !cover.named ? cover.cell->GetRuntimeData().loadedData : nullptr;
					if (!loaded || (!Loaded(*cover.cell) && (!cover.holds || cover.scannedAt == loaded->queuedRefCount)))
						continue;
					cover.scannedAt = loaded->queuedRefCount;
					late.push_back(cover.cell);
				}
			}
			for (auto* cell : late) {
				const auto roots = CollectCell(*cell);
				TerrainLock lock;
				if (const auto it = std::ranges::find_if(covers, [&](const Cover& a_cover) { return a_cover.kind == Kind::Cell && a_cover.cell == cell && !a_cover.named; }); it != covers.end()) {
					if (it->holds) {
						ShowLateLarge(*it);
						Hold(*it, roots);
					}
					if (Loaded(*cell))
						Name(*it, roots);
				}
			}
		}

		/** @brief Updates the segments of the LOD blocks under the shown covers. A block can also attach over a cover that was shown before it. */
		void HideCoveredLod(const RE::BGSTerrainManager& a_manager)
		{
			std::vector<RE::BGSTerrainNode*> nodes;
			for (auto& cover : covers) {
				if (!cover.whole)
					continue;
				auto* node = SegmentedNode(&a_manager, cover.x, cover.y);
				const void* block = SegmentedBlock(node);
				if (block && !cover.applied) {
					cover.applied = true;
					const auto us = static_cast<std::uint64_t>(Gates::GateMs(cover.openedNs, Util::ClockNs()) * 1000.0);
					sumUs.fetch_add(us, std::memory_order_relaxed);
					Util::AtomicMax(maxUs, us);
					drawn.fetch_add(1, std::memory_order_relaxed);
				}
				if (block && block != cover.appliedTo && std::ranges::find(nodes, node) == nodes.end())
					nodes.push_back(node);
				// Null while no block is loaded, since the next one can get the same address.
				cover.appliedTo = block;
			}
			for (auto* node : nodes)
				UpdateSegments(node);
		}

		/**
		 * @brief The main tick's idle point, each update. The walks read references' 3D and change their fades, which only the thread that
		 * attaches and detaches cells may do, and not beside the terrain manager's job.
		 */
		void FollowCovers()
		{
			auto* manager = RE::BGSTerrainManager::GetActiveManager();
			if (manager && !manager->rootNode)
				manager = nullptr;
			const auto* tes = RE::TES::GetSingleton();  // engine-read: the main tick, on the thread that moves the grid
			auto* world = manager && tes && !tes->interiorCell ? manager->worldSpace : nullptr;
			LeaveLargeWorld(manager, world);
			if (!world)
				return;
			ShowDrawnCovers(*manager);
			FollowKeptCells();
			FollowLateCells();
			TerrainLock lock;
			FollowLargeReferences(*manager);
			HideCoveredLod(*manager);
		}

		/**
		 * @brief The rectangle in which terrain LOD is lowered under the loaded cells' land, in world units. The engine takes the loaded
		 * grid, less an edge row or column whose middle cell has land that is still fading in. It takes a row whose cells are not attached
		 * yet as whole, so the terrain LOD sinks before there is land. Here every cell's land must be drawn.
		 */
		struct HighDetailRect
		{
			struct Rect
			{
				std::int32_t left, top, right, bottom;
			};

			static bool LandDrawn(const RE::TES& a_tes, std::int32_t a_x, std::int32_t a_y)
			{
				const auto half = static_cast<std::int32_t>(a_tes.gridCells->length / 2);
				const auto* cell = a_tes.gridCells->GetCell(static_cast<std::uint32_t>(a_x - a_tes.currentGridX + half), static_cast<std::uint32_t>(a_y - a_tes.currentGridY + half));
				if (!cell)
					return true;  // the worldspace has no such cell
				if (cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached)
					return false;
				const auto* land = cell->GetRuntimeData().cellLand;
				if (!land || !land->loadedData)
					return true;
				const auto* cover = Find(Kind::Land, a_x, a_y);
				return cover && cover->drawn;
			}

			static void thunk(RE::TES* a_tes, Rect* a_rect)
			{
				func(a_tes, a_rect);
				if (!a_tes->gridCells || a_tes->interiorCell)
					return;
				const auto half = static_cast<std::int32_t>(a_tes->gridCells->length / 2);
				std::int32_t x0 = a_tes->currentGridX - half, x1 = a_tes->currentGridX + half;
				std::int32_t y0 = a_tes->currentGridY - half, y1 = a_tes->currentGridY + half;
				TerrainLock lock;
				TakeDrawn();
				static std::vector<std::pair<std::int32_t, std::int32_t>> missing;
				missing.clear();
				for (std::int32_t x = x0; x <= x1; ++x)
					for (std::int32_t y = y0; y <= y1; ++y)
						if (!LandDrawn(*a_tes, x, y))
							missing.emplace_back(x, y);
				// Drops the edge with the most cells missing until none is left inside.
				while (!missing.empty() && x0 <= x1 && y0 <= y1) {
					std::array<std::uint32_t, 4> edges{};
					for (const auto& [x, y] : missing) {
						edges[0] += x == x0;
						edges[1] += x == x1;
						edges[2] += y == y0;
						edges[3] += y == y1;
					}
					const auto worst = std::ranges::max_element(edges) - edges.begin();
					if (worst == 0)
						++x0;
					else if (worst == 1)
						--x1;
					else if (worst == 2)
						++y0;
					else
						--y1;
					std::erase_if(missing, [&](const auto& a_at) { return a_at.first < x0 || a_at.first > x1 || a_at.second < y0 || a_at.second > y1; });
				}
				if (x0 > x1 || y0 > y1) {
					x1 = x0 - 1;
					y1 = y0 - 1;
				}
				*a_rect = { x0 * 4096, (y1 + 1) * 4096, (x1 + 1) * 4096, y0 * 4096 };
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief BGSTerrainNode::IsVisibleFromCell: whether LOD can be seen from the player's cell, by data computed for a camera near its
		 * ground. The engine drops the blocks that can't be, and loads them again from disk once the player reaches a cell that sees them.
		 * From a flight, a mountain or a free camera that leaves holes in the ground until the load ends. So every block in range stays,
		 * as the engine does it for a camera it knows to be high.
		 */
		struct TerrainVisibleFromCell
		{
			static bool thunk(RE::BGSTerrainNode*, RE::TESObjectCELL*, bool) { return true; }
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The world's end, on the game side: every cover closes and gives its references back to their fades. */
		void EndWorld()
		{
			TerrainLock lock;
			while (!covers.empty())
				Close(covers.back());
			keptCellsUnfollowed = true;
		}

		[[maybe_unused]] const bool g_coverHolders = Snapshot::Holders::Register({ .name = "DCLF.Lod.CoverHolds", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Any, .count = [] { return Snapshot::Holders::Count{ .items = heldCount.load(std::memory_order_relaxed) }; }, .holds = "a loaded cell's reference root, kept at fade amount 0 until its cell's LOD swaps out", .end = &EndWorld });

		template <class T>
		void Detour(REL::RelocationID a_id, const char* a_name)
		{
			stl::detour_thunk<T>(a_id);
			if (!T::func.address())
				::RenderGraph::Fatal("Drawcall Limit Fix", std::format("{} could not be hooked, so LOD and loaded cells would be drawn over each other", a_name));
		}
	}

	void Install()
	{
		Detour<CellFinishAttach>(REL::RelocationID(18594, 19063), "TESObjectCELL::FinishAttach");
		Detour<CellDetach>(REL::RelocationID(18655, 19130), "TESObjectCELL::Detach");
		Detour<CellHideTimeReached>(REL::RelocationID(18643, 19117), "TESObjectCELL::IsLODHideTimeReached");
		Detour<LargeCellLoaded>(REL::RelocationID(17816, 18231), "BGSLargeRefData::IsCellLoaded");
		Detour<TerrainUpdate>(REL::RelocationID(31017, 31802), "BGSTerrainManager::Update");
		if (!::RenderGraph::Engine::MainTick::AddIdle("DCLF's LOD covers", &FollowCovers))
			::RenderGraph::Fatal("Drawcall Limit Fix", "the main tick is not hooked, so LOD would be drawn over loaded cells");
		Detour<TerrainVisibleFromCell>(REL::RelocationID(31073, 31865), "BGSTerrainNode::IsVisibleFromCell");
		Detour<HighDetailRect>(REL::RelocationID(13167, 13312), "TES's loaded land rectangle");
	}

	void NoteDrawn(std::uint64_t a_token)
	{
		drawnTokens.Push(a_token);
	}

	Totals Take()
	{
		auto take = [](std::atomic<std::uint64_t>& a_count) { return a_count.exchange(0, std::memory_order_relaxed); };
		Totals taken{ .opened = take(opened), .drawn = take(drawn), .detached = take(detached), .segmentUpdates = take(segmentUpdates) };
		const auto sum = take(sumUs);
		taken.averageMs = taken.drawn ? static_cast<double>(sum) / 1000.0 / static_cast<double>(taken.drawn) : 0.0;
		taken.maxMs = static_cast<double>(take(maxUs)) / 1000.0;
		return taken;
	}
}
