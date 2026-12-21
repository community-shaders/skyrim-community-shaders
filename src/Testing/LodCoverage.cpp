#include "Testing/LodCoverage.h"

#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <array>
#include <chrono>
#include <fstream>
#include <span>
#include <unordered_map>

namespace Testing
{
	namespace
	{
		// Cells past the loaded grid that are followed too, so a cell is seen before it attaches and after it detaches.
		constexpr std::int32_t kMargin = 3;

		struct CellRow
		{
			std::int32_t state = -1, pending = -1, hideReached = -1;
			std::int32_t land = -1;         // 1: the loaded land has its mesh
			std::int32_t inHighDetail = 0;  // inside the range in which the LOD land is lowered
			std::int32_t terrainBlocks = 0, terrainLevel = 0;
			std::int32_t objectBlocks = 0, objectLevel = 0;
			std::int32_t segments = 0, segmentsOn = 0;    // of the cell, with triangles, in the plain shapes
			std::int32_t largeSegments = 0, largeOn = 0;  // in the large reference shapes
			std::int32_t largeState = -1;                 // the cell's large references: -1 not asked for, 0 loading, 1 loaded, 2 past the hide time
			std::int32_t largeRefs = 0, largeShown = 0;   // those with LOD, and the ones attached and not hidden
			std::int32_t largeFaded = 0;                  // of the shown, the ones faded in
			std::int32_t queued = -1;                     // references whose 3D is still loading, distant LOD or not
			std::int32_t refs = -1, refsWhole = -1;       // an attached cell's references with distant LOD, and the ones at least half faded in
			std::int32_t trees = 0, treesOn = 0;          // tree LOD instances of the cell, and those not hidden
			std::int32_t treesUnmatched = 0;              // shown, and the engine has not found the instance's reference yet
			std::int32_t treesOver = 0;                   // shown, and so is the reference's full tree
			std::int32_t treesOverFaded = 0;              // of those, the ones whose full tree is faded in
			std::int32_t treesMissing = 0;                // hidden, and the reference's full tree does not show either
			std::int32_t refsSeen = -1, largeSeen = 0;    // of refs and largeRefs, the ones that show
			auto operator<=>(const CellRow&) const = default;
		};

		std::ofstream out;
		std::unordered_map<std::uint64_t, CellRow> last;
		std::chrono::steady_clock::time_point start;
		std::uint32_t updates = 0;
		std::int32_t lastGrid[2] = { INT32_MIN, INT32_MIN };

		template <class T>
		bool Loaded(const T* a_handle)
		{
			return a_handle && ((((a_handle->flags & 0x70000000u) + 0xD0000000u) & 0xEFFFFFFFu) == 0) && a_handle->block;
		}

		bool Shown(const RE::NiAVObject* a_object)
		{
			return a_object && !a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		}

		/** @brief Whether the LOD shape stands for the cell's large references, as the engine decides it. */
		bool OfLargeReferences(const RE::BSGeometry* a_geometry)
		{
			for (std::uint16_t i = 0; i < a_geometry->extraDataSize; ++i)
				if (const auto* extra = a_geometry->extra[i]; extra && std::string_view(extra->GetRTTI()->GetName()) == "BSDistantObjectLargeRefExtraData")
					return *reinterpret_cast<const bool*>(reinterpret_cast<const std::byte*>(extra) + 0x18);
			return false;
		}

		// From this fade on an object counts as seen.
		constexpr float kSeen = 0.1f;

		/** @brief The fade the object is drawn with. At fade amount 0 it is not drawn, whatever its fade. */
		float FadeOf(const RE::NiAVObject& a_object)
		{
			auto* fade = const_cast<RE::NiAVObject&>(a_object).AsFadeNode();
			return !fade ? 1.0f : fade->GetFadeAmount() > 0.0f ? fade->GetRuntimeData().currentFade :
			                                                     0.0f;
		}

		void CountLargeReferences(const RE::TESWorldSpace& a_world, std::int32_t a_x, std::int32_t a_y, CellRow& a_row)
		{
			// The worldspace's loaded large reference cells: when their LOD may hide, and how many references are still loading.
			struct Loaded
			{
				std::uint32_t hideTime, pending;
			};
			auto& world = const_cast<RE::TESWorldSpace&>(a_world);
			const RE::CellID id(static_cast<std::int16_t>(a_y), static_cast<std::int16_t>(a_x));
			{
				RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(&world.unk2E0));
				const auto& loaded = reinterpret_cast<const RE::BSTHashMap<RE::CellID, Loaded>&>(world.unk318);
				if (const auto it = loaded.find(id); it != loaded.end())
					a_row.largeState = it->second.hideTime == ~0u ? 0 : it->second.hideTime < RE::GetDurationOfApplicationRunTime() ? 2 :
					                                                                                                                  1;
			}
			const auto& references = world.largeRefData.cellFormIDMapFiltered;
			const auto it = references.find(id);
			if (it == references.end() || !it->second)
				return;
			for (std::uint32_t i = 1; i <= it->second[0]; ++i) {
				const auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(it->second[i]);
				const auto* base = reference ? reference->GetBaseObject() : nullptr;
				constexpr std::uint32_t kHasLod = 0x8000;
				if (!base || !((reference->formFlags | base->formFlags) & kHasLod) || reference->IsDisabled() || reference->IsDeleted())
					continue;
				++a_row.largeRefs;
				const auto* object = reference->Get3D();
				if (!object || !object->parent || !Shown(object))
					continue;
				++a_row.largeShown;
				a_row.largeFaded += FadeOf(*object) >= 1.0f ? 1 : 0;
				a_row.largeSeen += FadeOf(*object) >= kSeen ? 1 : 0;
			}
		}

		void CountSegments(const RE::BGSDistantObjectBlock& a_block, std::uint32_t a_segment, CellRow& a_row)
		{
			for (const auto& child : a_block.node->GetChildren()) {
				auto* holder = child ? child->AsNode() : nullptr;
				auto* object = holder && !holder->GetChildren().empty() ? holder->GetChildren()[0].get() : nullptr;
				auto* geometry = object ? object->AsGeometry() : nullptr;
				if (!geometry || !Shown(holder) || !Shown(geometry) || geometry->GetType().get() != RE::BSGeometry::Type::kSubIndexTriShape)
					continue;
				const auto& data = static_cast<RE::BSSubIndexTriShape*>(geometry)->GetSubIndexedTrishapeRuntimeData();
				const bool large = OfLargeReferences(geometry);
				if (!data.segmentData || a_segment >= data.numSegments || !data.segmentData[a_segment].unkTriCount)
					continue;
				++(large ? a_row.largeSegments : a_row.segments);
				// The draw takes the runs of enabled segments, or the enabled segments themselves until the runs are built again.
				bool on = data.nonSegmented || (data.unk170 && data.segmentData[a_segment].unkFlags);
				for (std::uint32_t i = 0; i < data.numSegments && !data.unk170 && !on; ++i)
					on = data.segmentData[i].flags && data.segmentData[i].index <= data.segmentData[a_segment].index &&
					     data.segmentData[a_segment].index < data.segmentData[i].index + data.segmentData[i].numTris * 3;
				if (on)
					++(large ? a_row.largeOn : a_row.segmentsOn);
			}
		}

		// Counted before the terrain manager's lock is taken, since the walk takes the cell's.
		std::unordered_map<const RE::TESObjectCELL*, std::array<std::int32_t, 3>> references;

		void CountReferences(RE::TESObjectCELL& a_cell)
		{
			auto& [refs, whole, seen] = references[&a_cell];
			a_cell.ForEachReference([&](RE::TESObjectREFR* a_reference) {
				constexpr std::uint32_t kDistantLod = 1u << 15;
				const auto* base = a_reference ? a_reference->GetBaseObject() : nullptr;
				if (!base || a_reference->IsDisabled() || !(((a_reference->formFlags | base->formFlags) & kDistantLod) || base->Is(RE::FormType::Tree)))
					return RE::BSContainer::ForEachResult::kContinue;
				auto* object = a_reference->Get3D();
				if (!object || !object->parent || !Shown(object))
					return RE::BSContainer::ForEachResult::kContinue;
				// A tree's form need not say that it has LOD, and small plants are trees too. They have none.
				if (!((a_reference->formFlags | base->formFlags) & kDistantLod) && object->worldBound.radius < 256.0f)
					return RE::BSContainer::ForEachResult::kContinue;
				++refs;
				whole += FadeOf(*object) >= 0.5f ? 1 : 0;
				seen += FadeOf(*object) >= kSeen ? 1 : 0;
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		void CountTrees(const RE::BGSDistantTreeBlock& a_block, float a_x, float a_y, CellRow& a_row)
		{
			for (const auto* group : a_block.treeGroups) {
				if (!group)
					continue;
				for (const auto& instance : group->instances) {
					const float x = DirectX::PackedVector::XMConvertHalfToFloat(instance.x), y = DirectX::PackedVector::XMConvertHalfToFloat(instance.y);
					if (x < a_x || x >= a_x + 4096.0f || y < a_y || y >= a_y + 4096.0f)
						continue;
					++a_row.trees;
					const auto bits = reinterpret_cast<const std::uint8_t&>(instance.hidden);
					const bool on = a_block.allVisible || !(bits & 1);
					a_row.treesOn += on ? 1 : 0;
					if (!(bits & 2)) {
						a_row.treesUnmatched += on ? 1 : 0;
						continue;
					}
					const auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(instance.id);
					const auto* object = reference ? reference->Get3D() : nullptr;
					const float fade = object && object->parent && Shown(object) ? FadeOf(*object) : 0.0f;
					if (!on) {
						a_row.treesMissing += reference && !reference->IsDisabled() && fade < kSeen ? 1 : 0;
						continue;
					}
					a_row.treesOver += fade >= kSeen ? 1 : 0;
					a_row.treesOverFaded += fade >= 1.0f ? 1 : 0;
				}
			}
		}

		/** @brief The node's four children. They are one array of nodes, not the array of pointers CommonLib declares. */
		std::span<const RE::BGSTerrainNode, 4> ChildrenOf(const RE::BGSTerrainNode& a_node)
		{
			return std::span<const RE::BGSTerrainNode, 4>{ reinterpret_cast<const RE::BGSTerrainNode*>(a_node.children), 4 };
		}

		void CollectOwnedObjects(const RE::BGSTerrainNode& a_node, std::vector<const RE::NiAVObject*>& a_owned)
		{
			if (Loaded(a_node.objects))
				a_owned.push_back(a_node.objects->block->node.get());
			if (a_node.children)
				for (const auto& child : ChildrenOf(a_node))
					CollectOwnedObjects(child, a_owned);
		}

		/**
		 * @brief Object LOD blocks shown in the scene graph that no quadtree node holds, over or next to the loaded grid. A swap's outgoing
		 * blocks are such for a few frames. One that stays is drawn over whatever replaced it.
		 */
		void FollowStrayObjects(const RE::BGSTerrainManager& a_manager, const RE::TES& a_tes, double a_ms)
		{
			const auto& root = RE::BGSTerrainManager::GetLODObjectRoot();
			if (!root || !a_manager.rootNode)
				return;
			static std::vector<const RE::NiAVObject*> owned;
			owned.clear();
			CollectOwnedObjects(*a_manager.rootNode, owned);
			std::int32_t nearGrid = 0, all = 0;
			const float x = (static_cast<float>(a_tes.currentGridX) + 0.5f) * 4096.0f, y = (static_cast<float>(a_tes.currentGridY) + 0.5f) * 4096.0f;
			for (const auto& child : root->GetChildren()) {
				if (!Shown(child.get()) || std::ranges::find(owned, child.get()) != owned.end())
					continue;
				++all;
				const auto& bound = child->worldBound;
				nearGrid += std::hypot(bound.center.x - x, bound.center.y - y) < bound.radius + 2.5f * 4096.0f ? 1 : 0;
			}
			static std::pair<std::int32_t, std::int32_t> last{ -1, -1 };
			if (last != std::pair{ nearGrid, all }) {
				last = { nearGrid, all };
				out << std::format("{:.1f},{},stray,{},{}\n", a_ms, updates, nearGrid, all);
			}
		}

		void Follow(const RE::BGSTerrainNode& a_node, std::int32_t a_x, std::int32_t a_y, CellRow& a_row)
		{
			const auto level = static_cast<std::int32_t>(a_node.GetLODLevel());
			const std::int32_t dx = a_x - a_node.baseCellX, dy = a_y - a_node.baseCellY;
			if (level <= 0 || dx < 0 || dy < 0 || dx >= level || dy >= level)
				return;
			if (Loaded(a_node.objects) && a_node.objects->block->attached && Shown(a_node.objects->block->node.get())) {
				++a_row.objectBlocks;
				a_row.objectLevel = level;
				CountSegments(*a_node.objects->block, static_cast<std::uint32_t>(dx * level + dy), a_row);
			}
			if (Loaded(a_node.trees) && a_node.trees->block->attached)
				CountTrees(*a_node.trees->block, static_cast<float>(dx) * 4096.0f, static_cast<float>(dy) * 4096.0f, a_row);
			if (a_node.children)
				for (const auto& child : ChildrenOf(a_node))
					Follow(child, a_x, a_y, a_row);
		}

		// Land blocks this many cells around the grid are followed for coverage.
		constexpr std::int32_t kLandRadius = 48;
		std::unordered_map<std::uint64_t, std::uint32_t> lastLand;

		// The shown terrain blocks over each level 4 square: how many in the high half, the finest one's level in the low.
		std::unordered_map<std::uint64_t, std::uint32_t> shownLand;

		std::uint64_t SquareKey(std::int32_t a_x, std::int32_t a_y)
		{
			return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_x)) << 32) | static_cast<std::uint32_t>(a_y);
		}

		/** @brief Reads the blocks from the scene graph: a swap of DCLF's keeps the old block there, shown, after its node let go of it. */
		void CollectLand()
		{
			shownLand.clear();
			for (std::int32_t level = 4; level <= 32; level *= 2) {
				const auto* root = RE::BGSTerrainManager::GetLODLandRootForLevel(static_cast<std::uint32_t>(level));
				if (!Shown(root))
					continue;
				for (const auto& child : const_cast<RE::NiNode*>(root)->GetChildren()) {
					if (!Shown(child.get()))
						continue;
					auto* node = child->AsNode();
					bool land = child->AsGeometry() != nullptr;
					if (node)
						for (const auto& mesh : node->GetChildren())
							land |= Shown(mesh.get()) && mesh->AsGeometry();
					if (!land)
						continue;
					const auto x = static_cast<std::int32_t>(std::lround(child->world.translate.x / 4096.0f)), y = static_cast<std::int32_t>(std::lround(child->world.translate.y / 4096.0f));
					for (std::int32_t dx = 0; dx < level; dx += 4)
						for (std::int32_t dy = 0; dy < level; dy += 4) {
							auto [it, added] = shownLand.try_emplace(SquareKey(x + dx, y + dy), 0u);
							const auto finest = added ? static_cast<std::uint32_t>(level) : std::min(it->second & 0xFFFFu, static_cast<std::uint32_t>(level));
							it->second = ((it->second >> 16) + 1) << 16 | finest;
						}
				}
			}
		}

		std::uint32_t LandOver(std::int32_t a_x, std::int32_t a_y)
		{
			// Rounds down to the square, also below zero.
			const auto it = shownLand.find(SquareKey(a_x & ~3, a_y & ~3));
			return it != shownLand.end() ? it->second : 0u;
		}

		/** @brief Writes the blocks over each level 4 node. None is a hole unless the cell's own land is loaded. */
		void FollowLand(const RE::BGSTerrainNode& a_node, double a_ms)
		{
			const auto level = static_cast<std::int32_t>(a_node.GetLODLevel());
			const auto* tes = RE::TES::GetSingleton();
			if (level <= 0 || a_node.baseCellX > tes->currentGridX + kLandRadius || a_node.baseCellX + level < tes->currentGridX - kLandRadius ||
				a_node.baseCellY > tes->currentGridY + kLandRadius || a_node.baseCellY + level < tes->currentGridY - kLandRadius)
				return;
			if (level > 4 && a_node.children) {
				for (const auto& child : ChildrenOf(a_node))
					FollowLand(child, a_ms);
				return;
			}
			const auto value = LandOver(a_node.baseCellX, a_node.baseCellY);
			if (const auto [it, added] = lastLand.try_emplace(SquareKey(a_node.baseCellX, a_node.baseCellY), value); added || it->second != value) {
				it->second = value;
				out << std::format("{:.1f},{},land,{},{},{},{}\n", a_ms, updates, a_node.baseCellX, a_node.baseCellY, value >> 16, value & 0xFFFFu);
			}
		}

		/** @brief False in the middle of a grid move: the cells sit at the places of the grid before, or some have left it already. */
		bool GridSettled(const RE::TES& a_tes)
		{
			const auto half = static_cast<std::uint32_t>(a_tes.gridCells->length / 2);
			auto* centre = a_tes.gridCells->GetCell(half, half);
			const auto* at = centre ? centre->GetCoordinates() : nullptr;
			if (at && (at->cellX != a_tes.currentGridX || at->cellY != a_tes.currentGridY))
				return false;
			std::uint32_t held = 0;
			for (std::uint32_t x = 0; x < a_tes.gridCells->length; ++x)
				for (std::uint32_t y = 0; y < a_tes.gridCells->length; ++y)
					held += a_tes.gridCells->GetCell(x, y) ? 1 : 0;
			// A place outside the worldspace never holds a cell, so only a loss within one grid tells.
			static std::uint32_t most = 0;
			if (lastGrid[0] != a_tes.currentGridX || lastGrid[1] != a_tes.currentGridY)
				most = 0;
			most = std::max(most, held);
			return held == most;
		}

		void Record(const RE::BGSTerrainManager& a_manager)
		{
			const auto* tes = RE::TES::GetSingleton();
			if (!tes || !tes->gridCells || tes->interiorCell || !GridSettled(*tes) || !a_manager.rootNode || !a_manager.worldSpace)
				return;
			if (!out.is_open()) {
				const auto directory = RunDirectory();
				if (directory.empty())
					return;
				out.open(directory / "lod-coverage.csv");
				out << "ms,update,kind,x,y,state,pending,hide,land,range,terrain_blocks,terrain_level,object_blocks,object_level,segments,segments_on,large,large_on,large_state,large_refs,large_shown,large_faded,queued,refs,refs_whole,trees,trees_on,trees_unmatched,trees_over,trees_over_faded,trees_missing,refs_seen,large_seen\n";
				start = std::chrono::steady_clock::now();
			}
			const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			const std::int32_t size = tes->gridCells->length, half = size / 2;
			if (lastGrid[0] != tes->currentGridX || lastGrid[1] != tes->currentGridY) {
				lastGrid[0] = tes->currentGridX;
				lastGrid[1] = tes->currentGridY;
				out << std::format("{:.1f},{},grid,{},{},{},{}\n", ms, updates, lastGrid[0], lastGrid[1], size, a_manager.updateNodes.size());
			}
			using HideReached = bool (*)(const RE::TESObjectCELL*);
			static const REL::Relocation<HideReached> hideReached{ RELOCATION_ID(18643, 19117) };
			static const REL::Relocation<const float*> range{ RELOCATION_ID(513218, 390958) };
			if (static bool lastAbove = false; lastAbove != RE::BGSTerrainManager::CameraAboveMaxHeight()) {
				lastAbove = !lastAbove;
				out << std::format("{:.1f},{},above,{}\n", ms, updates, lastAbove ? 1 : 0);
			}
			CollectLand();
			FollowLand(*a_manager.rootNode, ms);
			FollowStrayObjects(a_manager, *tes, ms);
			std::unordered_map<std::uint64_t, CellRow> now;
			for (std::int32_t x = tes->currentGridX - half - kMargin; x <= tes->currentGridX + half + kMargin; ++x)
				for (std::int32_t y = tes->currentGridY - half - kMargin; y <= tes->currentGridY + half + kMargin; ++y) {
					CellRow row;
					const std::int32_t gridX = x - tes->currentGridX + half, gridY = y - tes->currentGridY + half;
					if (gridX >= 0 && gridY >= 0 && gridX < size && gridY < size)
						if (auto* cell = tes->gridCells->GetCell(gridX, gridY)) {
							row.state = static_cast<std::int32_t>(cell->cellState.underlying());
							if (const auto counts = references.find(cell); counts != references.end())
								std::tie(row.refs, row.refsWhole, row.refsSeen) = std::tie(counts->second[0], counts->second[1], counts->second[2]);
							if (const auto* loaded = cell->GetRuntimeData().loadedData) {
								row.pending = loaded->queuedDistantRefCount;
								row.queued = loaded->queuedRefCount;
								row.hideReached = hideReached(cell) ? 1 : 0;
							}
							const auto* land = cell->GetRuntimeData().cellLand;
							if (land && land->loadedData && land->loadedData->mesh[0])
								row.land = 1;
						}
					if (row.state < 0)
						// A cell that left the grid can still be attached.
						if (const auto it = a_manager.worldSpace->cellMap.find(RE::CellID(static_cast<std::int16_t>(y), static_cast<std::int16_t>(x))); it != a_manager.worldSpace->cellMap.end() && it->second) {
							row.state = static_cast<std::int32_t>(it->second->cellState.underlying());
							const auto* land = it->second->GetRuntimeData().cellLand;
							row.land = land && land->loadedData && land->loadedData->mesh[0] ? 1 : 0;
						}
					const float centreX = (static_cast<float>(x) + 0.5f) * 4096.0f, centreY = (static_cast<float>(y) + 0.5f) * 4096.0f;
					const float* detail = range.get();
					row.inHighDetail = std::abs(centreX - detail[0]) < detail[2] && std::abs(centreY - detail[1]) < detail[3];
					CountLargeReferences(*a_manager.worldSpace, x, y, row);
					row.terrainBlocks = static_cast<std::int32_t>(LandOver(x, y) >> 16);
					row.terrainLevel = static_cast<std::int32_t>(LandOver(x, y) & 0xFFFFu);
					Follow(*a_manager.rootNode, x, y, row);
					now[(static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(y)] = row;
				}
			for (const auto& [key, row] : now)
				if (const auto it = last.find(key); it == last.end() || it->second != row)
					out << std::format("{:.1f},{},cell,{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n", ms, updates, static_cast<std::int32_t>(key >> 32), static_cast<std::int32_t>(key), row.state,
						row.pending, row.hideReached, row.land, row.inHighDetail, row.terrainBlocks, row.terrainLevel, row.objectBlocks, row.objectLevel, row.segments, row.segmentsOn, row.largeSegments, row.largeOn, row.largeState, row.largeRefs, row.largeShown, row.largeFaded,
						row.queued, row.refs, row.refsWhole, row.trees, row.treesOn, row.treesUnmatched, row.treesOver, row.treesOverFaded, row.treesMissing, row.refsSeen, row.largeSeen);
			for (const auto& [key, row] : last)
				if (!now.contains(key))
					out << std::format("{:.1f},{},gone,{},{}\n", ms, updates, static_cast<std::int32_t>(key >> 32), static_cast<std::int32_t>(key));
			last = std::move(now);
		}

		struct ManagerUpdate
		{
			static void thunk(RE::BGSTerrainManager* a_manager, const RE::NiPoint3& a_position, const std::int32_t& a_type)
			{
				// Bits 0 and 1 are the calls in the middle of a grid move. Nothing is drawn between those and the update's own.
				if (!(a_type & 3) && a_manager && !a_manager->mapMode && a_manager == RE::BGSTerrainManager::GetActiveManager())
					RecordUpdate(*a_manager);
				func(a_manager, a_position, a_type);
			}
			static inline REL::Relocation<decltype(thunk)> func;

			/** @brief Before the update, so a row holds what the last one left once everything that follows it was done, as it was drawn. */
			static void RecordUpdate(const RE::BGSTerrainManager& a_manager)
			{
				references.clear();
				if (const auto* tes = RE::TES::GetSingleton(); tes && tes->gridCells)
					for (std::uint32_t x = 0; x < tes->gridCells->length; ++x)
						for (std::uint32_t y = 0; y < tes->gridCells->length; ++y)
							if (auto* cell = tes->gridCells->GetCell(x, y); cell && cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached)
								CountReferences(*cell);
				// The terrain manager's lock guards the quadtree.
				RE::BSSpinLockGuard lock(RE::BGSTerrainManager::GetCameraTerrainLock());
				++updates;
				Record(a_manager);
			}
		};
	}

	void InstallLodCoverage()
	{
		if (!Switches::On("CS_LOD_COVERAGE"))
			return;
		stl::detour_thunk<ManagerUpdate>(RELOCATION_ID(31017, 31802));
		logger::info("[TEST] LOD coverage: recording the terrain manager's updates");
	}
}
