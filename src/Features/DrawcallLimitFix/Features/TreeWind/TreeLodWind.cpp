// Tree Wind for the object LOD tree shapes DCLF draws (TreeLodWind.h). Four parts:
// - The capture: CopyLodShape classifies a sub-index shape under the LOD root with TreeShapes::Classify and copies its positions
//   and indices into the shape's record, on the capturing thread, which holds the shape. Nothing is copied while the sway is off,
//   so a change of the settings captures the LOD shapes again (Adopt).
// - The builds: the scene lane posts each resident shape's bend data build (TreeShapes::BuildBendData) to one background lane, which
//   keeps the LOD blocks' trunk cards, grouped crowns and trunk segments, and frees the positions. A shape that follows its block (a
//   crown built before its trunks, a tree-mod or grouped LOD4 crown, a trunk with segments) is built again from its units when the
//   block gains more, as the engine draws' BendWeights does.
// - The family: a shape gets rows in the tree LOD wind buffer once its data is built, as many as the data takes, so the buffer's size
//   follows the publications. The object records' word 6 names the first row, for every slot that draws a part of the shape.
// - The buffer (t99): rows 0-4 the frame's TreeWindCB, latched by the depth commit, so the Z-prepass and the colour pass read the same
//   frame's wind. Then the shapes' bend data. The commit that adopts a publication first sends what it lists and the version lacks.
// The shapes never cast, so only the Lighting stages sway them.

// TreeWindScene.h first, because volk must precede every Vulkan header.
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeLodWind.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneEvents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Commits.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CoordinatorComponents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameBindings.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"
#include "Features/DrawcallLimitFix/Core/Extensions/SceneResources.h"
#include "Features/DrawcallLimitFix/Core/Extensions/TableFamilies.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Uploads.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Versioned.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/SceneBufferSet.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/SceneBuffers.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/SceneMirror.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Tables.h"
#include "Features/TreeWind.h"
#include "Features/TreeWind/TreeShapes.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "Snapshot/EngineReads.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace DCLF::Features::TreeWind
{
	// Lighting's vertex stages read the buffer, so it sits in the registers their layout maps.
	static_assert(kLodWindRegister >= kVertexTextureFirst && kLodWindRegister < kTextureRegisters);

	namespace
	{
		using TreeShapes::Kind;

		constexpr std::uint32_t kRowBytes = 16;
		static_assert(sizeof(::TreeWind::WindCB) == kLodWindRows * kRowBytes, "the tree LOD wind buffer's first rows are not TreeWindCB");

		// What the captures copy by: bit 0 the sway is on, bit 1 tree-mod support. Stored by Adopt.
		constexpr std::uint32_t kModeSways = 1u << 0, kModeTreeMods = 1u << 1;
		std::atomic<std::uint32_t> captureMode{ 0 };

		/** @brief One LOD block's trunk cards. Its shapes share it, and it goes with the last of them. */
		struct LodBlock
		{
			TreeShapes::Block cards;       // the build lane's
			std::uint32_t generation = 0;  // the scene lane's: the cards' generation after the last build taken
		};

		constexpr std::uint32_t kNoRows = ~0u;

		/** @brief A tree shape: what its capture copied of it, then its builds and its rows. */
		struct LodShape
		{
			// Set by the capture.
			const void* vertexBuffer = nullptr;
			TreeShapes::ShapeFacts facts;
			Kind kind = Kind::None;
			bool treeMods = false;
			std::uint64_t blockKey = 0;

			// The build lane's after the capture. The first build frees the positions and indices.
			std::vector<RE::NiPoint3> positions;
			std::vector<std::uint16_t> indices;  // empty without a CPU index copy
			TreeShapes::CrownUnits units;        // a crown that may be built again

			// The scene lane's.
			std::shared_ptr<LodBlock> block;
			std::shared_ptr<const TreeShapes::BendRows> data;  // null: still
			std::size_t unitBytes = 0;                          // of units, as the last build left them
			std::uint32_t blockGeneration = 0;                  // the block's at the last build
			bool posted = false, built = false, followsCards = false, waits = false;
			std::vector<std::uint32_t> slots;  // the residents that draw it, one per drawn index range
			std::uint32_t first = kNoRows;     // its rows in the family
		};

		/** @brief The shape's record's copy. */
		struct ShapeCopy final : Api::GeometryCopy
		{
			std::shared_ptr<LodShape> shape;

			bool Same(const Api::GeometryCopy& a_other) const override
			{
				const auto& x = *shape;
				const auto& y = *static_cast<const ShapeCopy&>(a_other).shape;
				return x.vertexBuffer == y.vertexBuffer && x.facts.vertexCount == y.facts.vertexCount && x.blockKey == y.blockKey &&
				       x.facts.worldScale == y.facts.worldScale && x.kind == y.kind && x.treeMods == y.treeMods;
			}
		};

		// ---- The family: a range of rows per resident tree shape with bend data. Scene lane.

		Api::TableFamilyId lodFamily;           // install
		Api::CoordinatorComponentId lodComponent;  // install
		Api::SceneResourcesId lodSceneId;          // install

		struct ListedShape
		{
			std::shared_ptr<const TreeShapes::BendRows> data;
			std::uint32_t rows = 0;
			std::uint64_t generation = 0;  // counts up with every listing, so a commit sends those past the last it sent
		};

		/**
		 * @brief The family's columns: the listed shapes by their first row, the free row ranges, the ranges retired until no
		 * publication names them, and the rows in use. Each object's reference (objectRow) is its shape's first row.
		 */
		struct LodWindColumns
		{
			std::map<std::uint32_t, ListedShape> shapes;
			std::map<std::uint32_t, std::uint32_t> free;      // first row -> rows
			std::map<std::uint32_t, std::uint32_t> retiring;  // first row -> rows
			std::uint32_t end = kLodWindRows;
			std::uint64_t generations = 0;
		};

		std::shared_ptr<void> MakeColumns() { return std::make_shared<LodWindColumns>(); }

		void AssignColumns(void* a_to, const void* a_from) { *static_cast<LodWindColumns*>(a_to) = *static_cast<const LodWindColumns*>(a_from); }

		bool SameColumns(const void* a_left, const void* a_right)
		{
			const auto& x = *static_cast<const LodWindColumns*>(a_left);
			const auto& y = *static_cast<const LodWindColumns*>(a_right);
			if (x.end != y.end || x.generations != y.generations || x.free != y.free || x.retiring != y.retiring || x.shapes.size() != y.shapes.size())
				return false;
			for (auto a = x.shapes.begin(), b = y.shapes.begin(); a != x.shapes.end(); ++a, ++b)
				if (a->first != b->first || a->second.generation != b->second.generation)
					return false;
			return true;
		}

		// The generations go on, so the commits send what is listed after a clear.
		void ClearColumns(void* a_columns)
		{
			auto& columns = *static_cast<LodWindColumns*>(a_columns);
			columns.shapes.clear();
			columns.free.clear();
			columns.retiring.clear();
			columns.end = kLodWindRows;
		}

		/** @brief Gives a free range back, merged with its neighbours. A range at the end lowers the end instead. */
		void FreeRange(LodWindColumns& a_columns, std::uint32_t a_first, std::uint32_t a_rows)
		{
			auto next = a_columns.free.lower_bound(a_first);
			if (next != a_columns.free.begin()) {
				const auto previous = std::prev(next);
				if (previous->first + previous->second == a_first) {
					a_first = previous->first;
					a_rows += previous->second;
					a_columns.free.erase(previous);
				}
			}
			next = a_columns.free.lower_bound(a_first);
			if (next != a_columns.free.end() && a_first + a_rows == next->first) {
				a_rows += next->second;
				a_columns.free.erase(next);
			}
			if (a_first + a_rows == a_columns.end)
				a_columns.end = a_first;
			else
				a_columns.free.emplace(a_first, a_rows);
		}

		void RecycleRange(void* a_columns, std::uint32_t a_first)
		{
			auto& columns = *static_cast<LodWindColumns*>(a_columns);
			const auto it = columns.retiring.find(a_first);
			if (it == columns.retiring.end())
				return;
			const std::uint32_t rows = it->second;
			columns.retiring.erase(it);
			FreeRange(columns, a_first, rows);
		}

		/** @brief The first fitting free range, or rows past the end. */
		std::uint32_t AllocateRange(LodWindColumns& a_columns, std::uint32_t a_rows)
		{
			for (auto it = a_columns.free.begin(); it != a_columns.free.end(); ++it) {
				if (it->second < a_rows)
					continue;
				const std::uint32_t first = it->first;
				const std::uint32_t left = it->second - a_rows;
				a_columns.free.erase(it);
				if (left)
					a_columns.free.emplace(first + a_rows, left);
				return first;
			}
			const std::uint32_t first = a_columns.end;
			a_columns.end += a_rows;
			return first;
		}

		// The rows the buffer must hold, so a revision's reuse witnesses them rather than every write of the family.
		std::uint32_t ColumnRows(const void* a_columns) { return static_cast<const LodWindColumns*>(a_columns)->end; }

		// ---- The builds. Posted and taken by the scene lane; run one at a time on a background lane.

		struct BuildResult
		{
			std::shared_ptr<LodShape> shape;
			std::uint32_t blockGeneration = 0;  // the block's after this build
			TreeShapes::Built built = TreeShapes::Built::Still;
			bool followsCards = false;
			std::size_t unitBytes = 0;
			std::shared_ptr<const TreeShapes::BendRows> data;
		};

		// Taken by the next scene pass. The sway may start a frame late, so a result wakes none.
		RenderGraph::Frame::EventQueue<BuildResult> results;

		using BuildLane = RenderGraph::Frame::JobLane<std::function<void()>>;

		BuildLane& Builder()
		{
			// Builds are long CPU work, so they run in the scheduler's background arena.
			static BuildLane lane(RenderGraph::Frame::LaneDesc{ "tree LOD wind bend data", RenderGraph::Frame::Executor::Background },
				[](std::function<void()>& a_job) { a_job(); });
			return lane;
		}

		struct Stats
		{
			std::atomic<std::uint32_t> shapes = 0, slots = 0, ready = 0, still = 0, waiting = 0, building = 0, rows = 0;
			std::atomic<std::uint64_t> builds = 0, rebuilds = 0, vertices = 0, trees = 0, unitBytes = 0, sentBytes = 0;
		};

		Stats& Counters()
		{
			static Stats stats;
			return stats;
		}

		void Build(const std::shared_ptr<LodShape>& a_shape, const std::shared_ptr<LodBlock>& a_block)
		{
			ZoneScopedN("TreeWind::BuildLodBendData");
			auto& shape = *a_shape;
			BuildResult result{ .shape = a_shape };
			auto data = std::make_shared<TreeShapes::BendRows>();
			if (shape.positions.empty()) {
				result.built = TreeShapes::BuildCrown(a_block->cards, shape.units, *data);
			} else {
				TreeShapes::ShapeData source;
				source.positions = reinterpret_cast<const std::uint8_t*>(shape.positions.data());
				source.stride = sizeof(RE::NiPoint3);
				source.vertexCount = shape.facts.vertexCount;
				source.indices = shape.indices.empty() ? nullptr : shape.indices.data();
				source.triangleCount = shape.facts.triangleCount;
				source.worldScale = shape.facts.worldScale;
				source.treeName = shape.facts.treeName;
				// Keyed by vertex buffer, as the engine draws' builds are, so a shape captured again adds its trunk cards once.
				result.built = TreeShapes::BuildBendData(a_block->cards, shape.vertexBuffer, source, shape.kind, shape.treeMods, *data, shape.units);
				shape.positions = {};
				shape.indices = {};
				Counters().vertices += shape.facts.vertexCount;
			}
			// Only a shape that follows its block (a tree mod's crown, a grouped LOD4 crown, a trunk with segments) is built again
			// after it found its trunks.
			if (result.built != TreeShapes::Built::Waiting && !shape.units.FollowsBlock())
				shape.units = {};
			result.followsCards = !shape.units.units.empty();
			result.unitBytes = shape.units.Bytes();
			result.blockGeneration = a_block->cards.generation;
			if (result.built == TreeShapes::Built::Data) {
				data->shrink_to_fit();
				result.data = std::move(data);
			}
			results.Push(std::move(result));
		}

		/** @brief The component's state: the shapes the residents draw, the LOD blocks, and the shapes to build at the next pass. */
		struct LodComponent
		{
			std::unordered_map<std::uint32_t, std::shared_ptr<LodShape>> bySlot;
			std::map<std::pair<std::uint64_t, bool>, std::weak_ptr<LodBlock>> blocks;  // by world translate and tree-mod support
			std::vector<std::shared_ptr<LodShape>> toBuild;
		};

		std::shared_ptr<void> MakeLodComponent() { return std::make_shared<LodComponent>(); }

		LodWindColumns& MutableColumns(const Api::CoordinatorComponentContext& a_context)
		{
			return *static_cast<LodWindColumns*>(a_context.tables.families.Mutable(lodFamily).columns.get());
		}

		/** @brief Points a_slot's record at a_row. */
		void SetRow(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, std::uint32_t a_row)
		{
			auto& family = a_context.tables.families.Mutable(lodFamily);
			if (family.objectRow.size() <= a_slot)
				family.objectRow.resize(std::size_t(a_slot) + 1, Extensions::kNoFamilyRow);
			if (family.objectRow[a_slot] == a_row)
				return;
			family.objectRow[a_slot] = a_row;
			family.NoteWrite();
			a_context.tables.NoteChange(a_slot, kChangeBindings);
		}

		/** @brief Gives the shape's rows back. The records that name them are the caller's. */
		void FreeRows(const Api::CoordinatorComponentContext& a_context, LodShape& a_shape)
		{
			const std::uint32_t first = std::exchange(a_shape.first, kNoRows);
			if (first == kNoRows)
				return;
			auto& columns = MutableColumns(a_context);
			const auto it = columns.shapes.find(first);
			if (it == columns.shapes.end())
				return;
			columns.retiring[first] = it->second.rows;
			columns.shapes.erase(it);
			a_context.tables.Retire(SceneTables::kRetiredFamilyRow, first, lodFamily.index);
			a_context.tables.families.Mutable(lodFamily).NoteWrite();
		}

		/** @brief Gives the shape rows for its data, or none without any, and points its slots there. */
		void Place(const Api::CoordinatorComponentContext& a_context, LodShape& a_shape)
		{
			FreeRows(a_context, a_shape);
			if (a_shape.data) {
				auto& columns = MutableColumns(a_context);
				const auto rows = static_cast<std::uint32_t>(a_shape.data->size() / 4);
				a_shape.first = AllocateRange(columns, rows);
				columns.shapes[a_shape.first] = { a_shape.data, rows, ++columns.generations };
				a_context.tables.families.Mutable(lodFamily).NoteWrite();
			}
			for (const std::uint32_t slot : a_shape.slots)
				SetRow(a_context, slot, a_shape.data ? a_shape.first : Extensions::kNoFamilyRow);
		}

		/** @brief Whether the shape has no build yet, or is a crown whose LOD block gained trunk cards since its last. */
		bool Stale(const LodShape& a_shape)
		{
			return !a_shape.posted && (!a_shape.built || (a_shape.followsCards && a_shape.blockGeneration != a_shape.block->generation));
		}

		/** @brief A slot that no longer draws its tree shape, if it did. The last one gives the shape's rows back. */
		void UnlistShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& state = a_context.State<LodComponent>();
			const auto it = state.bySlot.find(a_slot);
			if (it == state.bySlot.end())
				return;
			const auto shape = std::move(it->second);
			state.bySlot.erase(it);
			std::erase(shape->slots, a_slot);
			SetRow(a_context, a_slot, Extensions::kNoFamilyRow);
			if (shape->slots.empty())
				FreeRows(a_context, *shape);
		}

		/** @brief A resident: listed with the tree shape the capture copied, or unlisted for anything else. */
		void ListShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			const auto& tables = a_context.tables;
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			const auto* record = geometry ? a_context.Mirror().Geometry(geometry) : nullptr;
			// Only the sub-index type has a copy contribution, so the copy is a ShapeCopy.
			const auto* copy = record ? static_cast<const ShapeCopy*>(record->copy.get()) : nullptr;
			auto& state = a_context.State<LodComponent>();
			if (const auto it = state.bySlot.find(a_slot); it != state.bySlot.end()) {
				if (copy && it->second == copy->shape)
					return;
				UnlistShape(a_context, a_slot);
			}
			if (!copy)
				return;
			const auto& shape = copy->shape;
			state.bySlot.emplace(a_slot, shape);
			shape->slots.push_back(a_slot);
			if (!shape->block) {
				auto& known = state.blocks[{ shape->blockKey, shape->treeMods }];
				shape->block = known.lock();
				if (!shape->block)
					known = shape->block = std::make_shared<LodBlock>();
			}
			if (shape->first != kNoRows)
				SetRow(a_context, a_slot, shape->first);
			else if (shape->data)
				Place(a_context, *shape);
			if (Stale(*shape))
				state.toBuild.push_back(shape);
		}

		/** @brief The tables are cleared: the residents list their shapes again. */
		void ResetShapes(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<LodComponent>();
			for (const auto& [slot, shape] : state.bySlot) {
				shape->slots.clear();
				shape->first = kNoRows;
			}
			state.bySlot.clear();
		}

		/** @brief Every pass: takes the finished builds and posts what is to be built. */
		void TakeBuilds(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<LodComponent>();
			const auto taken = results.Drain([&](BuildResult&& a_result) {
				auto& shape = *a_result.shape;
				shape.posted = false;
				shape.built = true;
				shape.blockGeneration = a_result.blockGeneration;
				shape.followsCards = a_result.followsCards;
				shape.unitBytes = a_result.unitBytes;
				shape.waits = a_result.built == TreeShapes::Built::Waiting;
				// Results come in build order, so the last holds the block's current generation.
				shape.block->generation = a_result.blockGeneration;
				const bool same = shape.data == a_result.data || (shape.data && a_result.data && *shape.data == *a_result.data);
				if (same)
					return;
				shape.data = std::move(a_result.data);
				if (!shape.slots.empty())
					Place(a_context, shape);
			});
			if (!taken && state.toBuild.empty())
				return;
			auto toBuild = std::exchange(state.toBuild, {});
			if (taken) {
				std::erase_if(state.blocks, [](const auto& a_block) { return a_block.second.expired(); });
				for (const auto& [slot, shape] : state.bySlot)
					if (slot == shape->slots.front() && Stale(*shape))
						toBuild.push_back(shape);
			}
			// Trunks first: a block's crowns follow the cards its trunks add.
			std::ranges::stable_partition(toBuild, [](const auto& a_shape) { return a_shape->kind == Kind::Trunk; });
			for (auto& shape : toBuild) {
				if (shape->slots.empty() || !Stale(*shape))
					continue;
				++(shape->built ? Counters().rebuilds : Counters().builds);
				shape->posted = true;
				Builder().Post([shape, block = shape->block] { Build(shape, block); });
			}

			auto& stats = Counters();
			std::uint32_t shapes = 0, ready = 0, still = 0, waiting = 0, building = 0;
			std::uint64_t trees = 0, unitBytes = 0;
			for (const auto& [slot, shape] : state.bySlot) {
				if (slot != shape->slots.front())
					continue;
				++shapes;
				building += shape->posted;
				unitBytes += shape->unitBytes;
				waiting += shape->waits;
				ready += shape->data != nullptr;
				still += shape->built && !shape->data && !shape->waits;
				if (shape->data)
					trees += shape->data->size() / 4 - (shape->facts.vertexCount + 63) / 64;
			}
			stats.shapes = shapes;
			stats.slots = static_cast<std::uint32_t>(state.bySlot.size());
			stats.ready = ready;
			stats.still = still;
			stats.waiting = waiting;
			stats.building = building;
			stats.trees = trees;
			stats.unitBytes = unitBytes;
		}

		// ---- The buffer. Setup and the commits on the render thread, the requirement on the snapshot builder.

		struct LodWindScene
		{
			Draws::Versioned rows;
		};

		std::shared_ptr<void> LodSetup(const Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<LodWindScene>();
			// Only the wind's rows are needed until a shape has bend data. The whole buffer is sent again when it grows, so it grows little.
			scene->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(64u, kRowBytes, "cs.dclf.tree-lod-wind"),
				{ .extent = { 0, kRowBytes, kRowBytes }, .policy = org::services::GrowthPolicy::Headroom(25, 64) });
			return scene;
		}

		void LodRegisterGraph(const Api::SceneResourcesGraph& a_graph)
		{
			if (const auto& scene = a_graph.State<LodWindScene>(); scene.rows)
				Draws::Register(a_graph.graph, org::ResourceIdentifier("cs.dclf.tree-lod-wind"), scene.rows);
		}

		const LodWindColumns* ColumnsOf(const SceneTables& a_tables) { return a_tables.families.Columns<LodWindColumns>(lodFamily); }

		void LodRequire(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& scene = a_requirements.State<LodWindScene>();
			const auto* columns = ColumnsOf(a_requirements.tables);
			if (scene.rows)
				Draws::UnitGroup{}.Add(scene.rows).Require(a_requirements.build, columns ? columns->end : kLodWindRows);
		}

		void LodFit(Api::SceneResourcesFit& a_fit)
		{
			const auto& scene = a_fit.State<LodWindScene>();
			if (scene.rows)
				a_fit.fit.familyRows[lodFamily.index] = static_cast<std::uint32_t>(std::min<std::uint64_t>(Draws::NamedUnits(a_fit.sealed, scene.rows), UINT32_MAX));
		}

		// The wind rows, copied into the adopted version by the depth epoch's first pass.
		void LodLatched(Api::SceneResourcesLatch& a_latch)
		{
			if (const auto& scene = a_latch.State<LodWindScene>(); scene.rows)
				a_latch.Latch(scene.rows, sizeof(::TreeWind::WindCB));
		}

		LodWindScene* LodSceneOf(const Draws::SceneBuffers& a_scene) { return Extensions::SceneResourcesOf<LodWindScene>(a_scene, lodSceneId); }

		/** @brief What the commits sent of the family, into which version. Render thread. */
		struct Sent
		{
			const void* version = nullptr;
			std::uint64_t serial = 0;
			std::uint64_t generation = 0;
		};

		/**
		 * @brief Every main commit sends the bend data the adopted publication lists and the adopted version lacks. The depth commit
		 * also latches the frame's wind, set in TreeWind::Reset like the engine draws' b3.
		 */
		void LodCommit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind == Api::CommitKind::Shadow)
				return;
			auto* scene = LodSceneOf(a_commit.scene);
			if (!scene || !scene->rows)
				return;
			if (const auto& treeWind = globals::features::treeWind; a_commit.kind == Api::CommitKind::Depth && a_commit.latched) {
				::TreeWind::WindCB wind{};
				if (treeWind.loaded)
					wind = treeWind.FrameWind();
				(*a_commit.latched)(scene->rows, &wind, sizeof(wind), 0);
			}

			static Sent sent;
			const auto& version = a_commit.adopted.Of(scene->rows);
			// A new version holds nothing yet.
			if (version.version.get() != sent.version || version.serial != sent.serial)
				sent = { version.version.get(), version.serial, 0 };
			const auto* columns = ColumnsOf(a_commit.tables);
			if (!columns || columns->generations == sent.generation)
				return;
			for (const auto& [first, shape] : columns->shapes) {
				if (shape.generation <= sent.generation || first >= version.units)
					continue;
				// What lies past a version still too small reads as zero, which is still. The larger version gets all of it.
				const std::size_t rows = std::min<std::uint64_t>(shape.rows, version.units - first);
				a_commit.uploads(scene->rows, shape.data->data(), rows * kRowBytes, std::uint64_t(first) * kRowBytes);
				Counters().sentBytes += rows * kRowBytes;
			}
			sent.generation = columns->generations;
			Counters().rows = columns->end;
		}

		void Select(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = LodSceneOf(a_select.scene); scene && scene->rows)
				a_select.buffer = &scene->rows;
		}

		/** @brief The world transform made from the locals up the parent chain, and whether the chain passes a_root. */
		bool ChainTransform(const RE::NiAVObject& a_object, const RE::NiNode* a_root, RE::NiTransform& a_out)
		{
			a_out = a_object.local;
			bool under = false;
			for (const RE::NiNode* parent = a_object.parent; parent; parent = parent->parent) {
				under = under || parent == a_root;
				a_out = parent->local * a_out;
			}
			return under;
		}

		/**
		 * @brief Main thread, at the frame start: a change of the settings captures every attached LOD shape again, a few a frame,
		 * because the copies are made for the settings they were captured under.
		 */
		void Adopt(const Api::AdoptionContext&)
		{
			static std::vector<RE::NiPointer<RE::BSGeometry>> recapture;
			const auto& treeWind = globals::features::treeWind;
			const std::uint32_t mode = !treeWind.loaded || !treeWind.settings.Enabled ? 0u : kModeSways | (treeWind.settings.TreeModSupport ? kModeTreeMods : 0u);
			// Stored before the walk: a shape attached during it is captured with the new mode.
			if (captureMode.exchange(mode, std::memory_order_acq_rel) != mode) {
				recapture.clear();
				if (const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton()); tes && tes->lodLandRoot)
					RE::BSVisit::TraverseScenegraphGeometries(tes->lodLandRoot, [&](RE::BSGeometry* a_geometry) {
						if (a_geometry->GetType() == RE::BSGeometry::Type::kSubIndexTriShape)
							recapture.emplace_back(a_geometry);
						return RE::BSVisit::BSVisitControl::kContinue;
					});
			}
			using Clock = std::chrono::steady_clock;
			const auto until = Clock::now() + std::chrono::milliseconds(1);
			while (!recapture.empty() && Clock::now() < until) {
				if (recapture.back()->parent)
					Scene::PushGeometryUpdate(recapture.back().get(), SceneCapture::GeometryRecord::kRenderer);
				recapture.pop_back();
			}
		}
	}

	std::shared_ptr<const Api::GeometryCopy> CopyLodShape(const void* a_geometry)
	{
		const std::uint32_t mode = captureMode.load(std::memory_order_acquire);
		if (!a_geometry || !(mode & kModeSways) || !Extensions::ObjectClassOn(Api::ObjectClass::LodObjects))
			return nullptr;
		const auto& geometry = *static_cast<const RE::BSGeometry*>(a_geometry);
		const auto& data = geometry.GetGeometryRuntimeData();
		const auto* property = data.shaderProperty.get();
		auto* renderer = data.rendererData;
		if (!property || !renderer || !renderer->rawVertexData || !renderer->vertexBuffer || data.skinInstance)
			return nullptr;
		const auto& shape = static_cast<const RE::BSTriShape&>(geometry).GetTrishapeRuntimeData();
		TreeShapes::ShapeFacts facts;
		facts.propertyFlags = property->flags.underlying();
		facts.subIndex = true;
		facts.triShape = true;
		facts.treeName = TreeShapes::IsTreeShapeName(geometry.name.c_str());
		facts.vertexCount = shape.vertexCount;
		facts.triangleCount = shape.triangleCount;
		// Before the scale is known, which only rules out more.
		const bool treeMods = (mode & kModeTreeMods) != 0;
		if (!facts.vertexCount || TreeShapes::Classify(facts, treeMods) == Kind::None)
			return nullptr;
		// Positions must be full-precision floats at offset 0, as the engine draws' BendWeights reads them.
		auto& desc = renderer->vertexDesc;
		const std::uint32_t stride = desc.GetSize();
		if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
			return nullptr;
		// Only object LOD: the shape's chain passes the LOD root. Its world is made from the locals, which the capture's attach has set,
		// since the world update may not have run yet.
		const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
		RE::NiTransform world;
		if (!tes || !tes->lodLandRoot || !ChainTransform(geometry, tes->lodLandRoot, world))
			return nullptr;

		facts.worldScale = world.scale;
		const Kind kind = TreeShapes::Classify(facts, treeMods);
		if (kind == Kind::None)
			return nullptr;

		auto copied = std::make_shared<LodShape>();
		copied->vertexBuffer = renderer->vertexBuffer;
		copied->facts = facts;
		copied->kind = kind;
		copied->treeMods = treeMods;
		copied->blockKey = TreeShapes::BlockKey(world.translate.x, world.translate.y);
		copied->positions.resize(facts.vertexCount);
		const auto* raw = static_cast<const std::uint8_t*>(renderer->rawVertexData);
		for (std::uint32_t i = 0; i < facts.vertexCount; ++i) {
			const auto* f = reinterpret_cast<const float*>(raw + std::size_t(i) * stride);
			copied->positions[i] = { f[0], f[1], f[2] };
		}
		if (const auto* indices = reinterpret_cast<const std::uint16_t*>(renderer->rawIndexData))
			copied->indices.assign(indices, indices + std::size_t(facts.triangleCount) * 3);

		auto copy = std::make_shared<ShapeCopy>();
		copy->shape = std::move(copied);
		return copy;
	}

	std::string LodWindLine()
	{
		auto& stats = Counters();
		return fmt::format(
			"[DCLF] tree LOD wind: {} object LOD tree shapes in {} draws: {} with bend data ({} tree sections), {} still, {} waiting for their block's "
			"trunks, {} building; {} builds of {} vertices, {} crown rebuilds ({} KiB of crown units kept); {} rows in use ({} KiB), {} KiB sent",
			stats.shapes.load(), stats.slots.load(), stats.ready.load(), stats.trees.load(), stats.still.load(), stats.waiting.load(), stats.building.load(),
			stats.builds.load(), stats.vertices.load(), stats.rebuilds.load(), stats.unitBytes.load() / 1024, stats.rows.load(),
			std::uint64_t(stats.rows.load()) * kRowBytes / 1024, stats.sentBytes.load() / 1024);
	}

	void RegisterLodWind(Api::InstallContext& a_context)
	{
		lodFamily = a_context.RegisterTableFamily({ .name = "tree LOD wind", .make = &MakeColumns, .assign = &AssignColumns, .same = &SameColumns,
			.clear = &ClearColumns, .recycle = &RecycleRange, .recordWord = kLodRecordWord, .recordTag = false, .rows = &ColumnRows });
		lodComponent = a_context.RegisterCoordinatorComponent({ .name = "tree-lod-wind",
			.make = &MakeLodComponent,
			.residency = { .resident = &ListShape, .left = &UnlistShape },
			.retirement = { .reset = &ResetShapes },
			.commit = { .take = &TakeBuilds },
			.adoption = { .adopt = &Adopt } });
		lodSceneId = a_context.RegisterSceneResources(
			{ .name = "tree-lod-wind", .setup = &LodSetup, .registerGraph = &LodRegisterGraph, .require = &LodRequire, .fit = &LodFit, .latched = &LodLatched });
		a_context.RegisterCommitHook({ .name = "tree-lod-wind", .commit = &LodCommit });
		a_context.RegisterFrameBinding({ .name = "tree LOD wind SRV", .textureRegister = kLodWindRegister, .select = &Select });
	}
}
