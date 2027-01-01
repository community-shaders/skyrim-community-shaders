// Tree Wind for the object LOD tree shapes DCLF draws.
// - CopyLodShape classifies a sub-index shape under the LOD root and copies its positions and indices. Nothing is copied while the sway is
//   off, so a change of the settings captures the LOD shapes again (Adopt).
// - One background lane builds the bend data (TreeShapes), keeps the LOD blocks' trunk cards, crowns and segments, and frees the positions.
//   A shape that follows its block is built again from its units when the block gains more.
// - Once built, a shape gets rows in the tree LOD wind buffer (t99). The object records' word 6 names the first row.
// - Rows 0-4 of the buffer are the frame's TreeWindCB, latched by the depth commit, so the Z-prepass and the colour pass read the same wind.
// The shapes never cast, so only the Lighting stages sway them.

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeLodWind.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/TreeWind.h"
#include "Features/TreeWind/TreeShapes.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>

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
	// Within the registers the layout of Lighting's vertex stages maps.
	static_assert(kLodWindRegister >= kVertexTextureFirst && kLodWindRegister < kTextureRegisters);

	namespace
	{
		using TreeShapes::Kind;

		constexpr std::uint32_t kRowBytes = 16;
		static_assert(sizeof(::TreeWind::WindCB) == kLodWindRows * kRowBytes, "the tree LOD wind buffer's first rows are not TreeWindCB");

		// What the captures copy by: bit 0 the sway is on, bit 1 tree-mod support. Stored by Adopt.
		constexpr std::uint32_t kModeSways = 1u << 0, kModeTreeMods = 1u << 1;
		std::atomic<std::uint32_t> captureMode{ 0 };

		/** @brief One LOD block's trunk cards, shared by its shapes. */
		struct LodBlock
		{
			TreeShapes::Block cards;       // the build lane's
			std::uint32_t generation = 0;  // the scene lane's: the cards' generation after the last build taken
		};

		constexpr std::uint32_t kNoRows = ~0u;

		struct LodShape
		{
			const void* vertexBuffer = nullptr;
			TreeShapes::ShapeFacts facts;
			Kind kind = Kind::None;
			bool treeMods = false;
			std::uint64_t blockKey = 0;

			// The build lane's after the capture.
			std::vector<RE::NiPoint3> positions;
			std::vector<std::uint16_t> indices;  // empty without a CPU index copy
			TreeShapes::CrownUnits units;        // a crown that may be built again

			// The scene lane's.
			std::shared_ptr<LodBlock> block;
			std::shared_ptr<const TreeShapes::BendRows> data;  // null: still
			std::size_t unitBytes = 0;                         // of units, as the last build left them
			std::uint32_t blockGeneration = 0;                 // the block's at the last build
			bool posted = false, built = false, followsCards = false, waits = false;
			std::vector<std::uint32_t> slots;  // the residents that draw it, one per drawn index range
			std::uint32_t first = kNoRows;     // its rows in the family

			std::atomic<bool> listed{ false };  // slots is not empty. The scene lane writes it, the build lane reads it
		};

		struct ShapeCopy final : Api::GeometryCopy
		{
			std::shared_ptr<LodShape> shape;

			bool Same(const Api::GeometryCopy& a_other) const override
			{
				const auto* other = Api::CopyAs<ShapeCopy>(&a_other);
				if (!other)
					return false;
				const auto& x = *shape;
				const auto& y = *other->shape;
				return x.vertexBuffer == y.vertexBuffer && x.facts.vertexCount == y.facts.vertexCount && x.blockKey == y.blockKey &&
				       x.facts.worldScale == y.facts.worldScale && x.kind == y.kind && x.treeMods == y.treeMods;
			}
		};

		// The family. Scene lane.

		Api::TableFamilyId lodFamily;              // install
		Api::CoordinatorComponentId lodComponent;  // install
		Api::SceneResourcesId lodSceneId;          // install

		struct ListedShape
		{
			std::shared_ptr<const TreeShapes::BendRows> data;
			std::uint32_t rows = 0;
			std::uint64_t generation = 0;  // counts up with every listing, so a commit sends those past the last it sent
		};

		/** @brief The listed shapes by their first row, the free row ranges, and the ranges retired until no publication names them. */
		struct LodWindColumns
		{
			std::map<std::uint32_t, ListedShape> shapes;
			org::buffers::FreeRuns free;
			std::map<std::uint32_t, std::uint32_t> retiring;  // first row -> rows
			std::uint32_t end = kLodWindRows;
			std::uint64_t generations = 0;
		};

		std::shared_ptr<void> MakeColumns() { return std::make_shared<LodWindColumns>(); }

		void AssignColumns(void* a_to, const void* a_from) { *static_cast<LodWindColumns*>(a_to) = *static_cast<const LodWindColumns*>(a_from); }

		void ClearColumns(void* a_columns)
		{
			auto& columns = *static_cast<LodWindColumns*>(a_columns);
			columns.shapes.clear();
			columns.free.clear();
			columns.retiring.clear();
			columns.end = kLodWindRows;
		}

		void RecycleRange(void* a_columns, std::uint32_t a_first)
		{
			auto& columns = *static_cast<LodWindColumns*>(a_columns);
			const auto it = columns.retiring.find(a_first);
			if (it == columns.retiring.end())
				return;
			org::buffers::ReturnRange(columns.free, columns.end, a_first, it->second);
			columns.retiring.erase(it);
		}

		// So a revision's reuse does not depend on every write of the family.
		std::uint32_t ColumnRows(const void* a_columns) { return static_cast<const LodWindColumns*>(a_columns)->end; }

		// The builds. Posted and taken by the scene lane, run one at a time on a background lane.

		struct BuildResult
		{
			std::shared_ptr<LodShape> shape;
			std::uint32_t blockGeneration = 0;  // the block's after this build
			bool skipped = false;               // no resident drew the shape when its build came up
			TreeShapes::Built built = TreeShapes::Built::Still;
			bool followsCards = false;
			std::size_t unitBytes = 0;
			std::shared_ptr<const TreeShapes::BendRows> data;
		};

		// The sway may start a frame late, so a result wakes no scene pass.
		RenderGraph::Frame::EventQueue<BuildResult> results;

		using BuildLane = RenderGraph::Frame::JobLane<std::function<void()>>;

		BuildLane& Builder()
		{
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
			// Its cell has gone while it waited. Fast travel queues thousands of these, each with a copy of its vertices.
			if (!shape.listed.load(std::memory_order_acquire)) {
				result.skipped = true;
				results.Push(std::move(result));
				return;
			}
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
				// Keyed by vertex buffer, so a shape captured again adds its trunk cards once.
				result.built = TreeShapes::BuildBendData(a_block->cards, shape.vertexBuffer, source, shape.kind, shape.treeMods, *data, shape.units);
				// Not {}, which empties a vector and keeps its memory.
				shape.positions = std::vector<RE::NiPoint3>();
				shape.indices = std::vector<std::uint16_t>();
				Counters().vertices += shape.facts.vertexCount;
			}
			// Only a shape that follows its block is built again after it found its trunks.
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

		struct LodComponent
		{
			std::unordered_map<std::uint32_t, std::shared_ptr<LodShape>> bySlot;
			std::map<std::pair<std::uint64_t, bool>, std::weak_ptr<LodBlock>> blocks;  // by world translate and tree-mod support
			std::vector<std::shared_ptr<LodShape>> toBuild;
			bool changed = false;  // since the last Count
		};

		std::shared_ptr<void> MakeLodComponent() { return std::make_shared<LodComponent>(); }

		LodWindColumns& MutableColumns(const Api::CoordinatorComponentContext& a_context)
		{
			return *static_cast<LodWindColumns*>(a_context.tables.families.Mutable(lodFamily).columns.get());
		}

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

		/** @brief The records that name the rows are the caller's. */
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
			a_context.tables.Retire(LiveTables::kRetiredFamilyRow, first, lodFamily.index);
			a_context.tables.families.Mutable(lodFamily).NoteWrite();
		}

		void Place(const Api::CoordinatorComponentContext& a_context, LodShape& a_shape)
		{
			FreeRows(a_context, a_shape);
			if (a_shape.data) {
				auto& columns = MutableColumns(a_context);
				const auto rows = static_cast<std::uint32_t>(a_shape.data->size() / 4);
				a_shape.first = org::buffers::AllocateRange(columns.free, columns.end, rows);
				columns.shapes[a_shape.first] = { a_shape.data, rows, ++columns.generations };
				a_context.tables.families.Mutable(lodFamily).NoteWrite();
			}
			for (const std::uint32_t slot : a_shape.slots)
				SetRow(a_context, slot, a_shape.data ? a_shape.first : Extensions::kNoFamilyRow);
		}

		/** @brief True without a build, or for a crown whose block gained trunk cards since its last. */
		bool Stale(const LodShape& a_shape)
		{
			return !a_shape.posted && (!a_shape.built || (a_shape.followsCards && a_shape.blockGeneration != a_shape.block->generation));
		}

		/** @brief The last slot that leaves gives the shape's rows back. */
		void UnlistShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& state = a_context.State<LodComponent>();
			const auto it = state.bySlot.find(a_slot);
			if (it == state.bySlot.end())
				return;
			const auto shape = std::move(it->second);
			state.bySlot.erase(it);
			state.changed = true;
			std::erase(shape->slots, a_slot);
			SetRow(a_context, a_slot, Extensions::kNoFamilyRow);
			if (shape->slots.empty()) {
				shape->listed.store(false, std::memory_order_release);
				FreeRows(a_context, *shape);
			}
		}

		void ListShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			const auto& tables = a_context.tables;
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			const auto* record = geometry ? a_context.Mirror().Geometry(geometry) : nullptr;
			const auto* copy = record ? Api::CopyAs<ShapeCopy>(record->copy.get()) : nullptr;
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
			state.changed = true;
			shape->slots.push_back(a_slot);
			shape->listed.store(true, std::memory_order_release);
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
				shape->listed.store(false, std::memory_order_release);
				shape->first = kNoRows;
			}
			state.bySlot.clear();
			state.changed = true;
		}

		/** @brief The report's numbers of the resident shapes. */
		void Count(const LodComponent& a_state)
		{
			auto& stats = Counters();
			std::uint32_t shapes = 0, ready = 0, still = 0, waiting = 0, building = 0, rows = kLodWindRows;
			std::uint64_t trees = 0, unitBytes = 0;
			for (const auto& [slot, shape] : a_state.bySlot) {
				if (slot != shape->slots.front())
					continue;
				++shapes;
				building += shape->posted;
				unitBytes += shape->unitBytes;
				waiting += shape->waits;
				ready += shape->data != nullptr;
				still += shape->built && !shape->data && !shape->waits;
				if (shape->data) {
					const auto shapeRows = static_cast<std::uint32_t>(shape->data->size() / 4);
					rows += shapeRows;
					trees += shapeRows - (shape->facts.vertexCount + 63) / 64;
				}
			}
			stats.shapes = shapes;
			stats.slots = static_cast<std::uint32_t>(a_state.bySlot.size());
			stats.ready = ready;
			stats.still = still;
			stats.waiting = waiting;
			stats.building = building;
			stats.rows = rows;
			stats.trees = trees;
			stats.unitBytes = unitBytes;
		}

		/** @brief Posts the stale shapes. a_taken: builds were taken, which may have made other shapes stale. */
		void PostBuilds(LodComponent& a_state, bool a_taken)
		{
			auto toBuild = std::exchange(a_state.toBuild, {});
			if (a_taken) {
				std::erase_if(a_state.blocks, [](const auto& a_block) { return a_block.second.expired(); });
				for (const auto& [slot, shape] : a_state.bySlot)
					if (slot == shape->slots.front() && Stale(*shape))
						toBuild.push_back(shape);
			}
			// Trunks first, since a block's crowns follow the cards they add.
			std::ranges::stable_partition(toBuild, [](const auto& a_shape) { return a_shape->kind == Kind::Trunk; });
			for (auto& shape : toBuild) {
				if (shape->slots.empty() || !Stale(*shape))
					continue;
				++(shape->built ? Counters().rebuilds : Counters().builds);
				shape->posted = true;
				Builder().Post([shape, block = shape->block] { Build(shape, block); });
			}
		}

		void TakeBuilds(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<LodComponent>();
			const auto taken = results.Drain([&](BuildResult&& a_result) {
				auto& shape = *a_result.shape;
				shape.posted = false;
				// Listed again since, it is still stale, and goes back in the queue below.
				if (a_result.skipped)
					return;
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
			if (taken || !state.toBuild.empty()) {
				PostBuilds(state, taken);
				state.changed = true;
			}
			if (std::exchange(state.changed, false))
				Count(state);
		}

		// The buffer. Setup and the commits run on the render thread, the requirement on the snapshot builder.

		struct LodWindScene
		{
			Draws::Versioned rows;
		};

		std::shared_ptr<void> LodSetup(Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<LodWindScene>();
			// The whole buffer is sent again when it grows, so it starts with the wind's rows and grows rarely.
			scene->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(64u, kRowBytes, "cs.dclf.tree-lod-wind"),
				{ .extent = { 0, kRowBytes, kRowBytes }, .policy = org::services::GrowthPolicy::Headroom(25, 64) });
			a_setup.PerFamily(lodFamily, { scene->rows }, kLodWindRows);
			a_setup.Latched(scene->rows, sizeof(::TreeWind::WindCB));
			return scene;
		}

		const LodWindColumns* ColumnsOf(const SceneTables& a_tables) { return a_tables.families.Columns<LodWindColumns>(lodFamily); }

		LodWindScene* LodSceneOf(const Draws::SceneBuffers& a_scene) { return Extensions::SceneResourcesOf<LodWindScene>(a_scene, lodSceneId); }

		/** @brief What the commits sent of the family, into which version. Render thread. */
		struct Sent
		{
			const void* version = nullptr;
			std::uint64_t serial = 0;
			std::uint64_t generation = 0;
		};

		/** @brief Sends the bend data the adopted version lacks. The depth commit also latches the frame's wind, set in TreeWind::BeginRender. */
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
			if (version.version.get() != sent.version || version.serial != sent.serial)
				sent = { version.version.get(), version.serial, 0 };
			const auto* columns = ColumnsOf(a_commit.tables);
			if (!columns || columns->generations == sent.generation)
				return;
			for (const auto& [first, shape] : columns->shapes) {
				if (shape.generation <= sent.generation || first >= version.units)
					continue;
				// What lies past a version still too small reads as zero, which is still.
				const std::size_t rows = std::min<std::uint64_t>(shape.rows, version.units - first);
				a_commit.uploads(scene->rows, shape.data->data(), rows * kRowBytes, std::uint64_t(first) * kRowBytes);
				Counters().sentBytes += rows * kRowBytes;
			}
			sent.generation = columns->generations;
		}

		void Select(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = LodSceneOf(a_select.scene); scene && scene->rows)
				a_select.buffer = &scene->rows;
		}

		/** @brief Also whether the parent chain passes a_root. */
		bool ChainTransform(const RE::NiAVObject& a_object, const RE::NiNode* a_root, RE::NiTransform& a_out)
		{
			a_out = a_object.local;
			bool under = false;
			for (const RE::NiNode* parent = a_object.parent; parent; parent = parent->parent) {  // lifetime-ok: in a_object's capture, a write hook or the main thread
				under = under || parent == a_root;
				a_out = parent->local * a_out;
			}
			return under;
		}

		// Main thread. Never destroyed, because nothing may release engine objects while the process is torn down.
		auto& recapture = *new std::vector<RE::NiPointer<RE::BSGeometry>>();  // holder: DCLF.TreeLodWind.Recapture
		// A world's end dropped shapes still waiting, but LOD stays attached across it, so the next frame start asks for them again.
		bool recaptureAgain = false;
		[[maybe_unused]] const bool g_recaptureHolders = Snapshot::Holders::Register({ .name = "DCLF.TreeLodWind.Recapture", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = recapture.size() }; }, .holds = "an attached LOD shape waiting to be captured under the changed settings", .end = [] { recaptureAgain = recaptureAgain || !std::exchange(recapture, {}).empty(); } });

		/** @brief Main thread, at the frame start: a change of the settings captures every attached LOD shape again, a few a frame. */
		void Adopt(const Api::AdoptionContext&)
		{
			const auto& treeWind = globals::features::treeWind;
			const std::uint32_t mode = !treeWind.loaded || !treeWind.settings.Enabled.Adopted() ? 0u : kModeSways | (treeWind.settings.TreeModSupport.Adopted() ? kModeTreeMods : 0u);
			// Stored before the walk, so a shape attached during it is captured with the new mode.
			const bool again = std::exchange(recaptureAgain, false);
			if (captureMode.exchange(mode, std::memory_order_acq_rel) != mode || again) {
				recapture.clear();
				if (const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton()); tes && tes->lodLandRoot)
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
		if (!a_geometry || !(mode & kModeSways))
			return nullptr;
		const auto& geometry = *static_cast<const RE::BSGeometry*>(a_geometry);  // lifetime-ok: in a_geometry's capture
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
		const bool treeMods = (mode & kModeTreeMods) != 0;
		if (!facts.vertexCount || TreeShapes::Classify(facts, treeMods) == Kind::None)
			return nullptr;
		auto& desc = renderer->vertexDesc;
		const std::uint32_t stride = desc.GetSize();
		if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
			return nullptr;
		// Only object LOD. The world is made from the locals, because the world update may not have run yet.
		const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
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
		lodFamily = a_context.RegisterTableFamily({ .name = "tree LOD wind", .make = &MakeColumns, .assign = &AssignColumns, .clear = &ClearColumns, .recycle = &RecycleRange, .recordWord = kLodRecordWord, .recordTag = false, .rows = &ColumnRows });
		lodComponent = a_context.RegisterCoordinatorComponent({ .name = "tree-lod-wind",
			.make = &MakeLodComponent,
			.residency = { .resident = &ListShape, .left = &UnlistShape },
			.retirement = { .reset = &ResetShapes },
			.commit = { .take = &TakeBuilds },
			.adoption = { .adopt = &Adopt } });
		lodSceneId = a_context.RegisterSceneResources(
			{ .name = "tree-lod-wind", .setup = &LodSetup });
		a_context.RegisterCommitHook({ .name = "tree-lod-wind", .commit = &LodCommit });
		a_context.RegisterFrameBinding({ .name = "tree LOD wind SRV", .textureRegister = kLodWindRegister, .select = &Select });
	}
}
