// Tree Wind for the object LOD tree shapes DCLF draws (TreeLodWind.h). Four parts:
// - The capture: CaptureLodShape classifies a sub-index shape under the LOD root with TreeShapes::Classify and copies its positions
//   and indices, on the capturing thread, which holds the shape. Classification uses the widest settings (tree-mod support on, the LOD4
//   ring), and the build classifies again with the real ones.
// - The family: each resident shape with a copy gets a block of rows in the tree LOD wind buffer, allocated on the scene lane from
//   its vertex count, so the buffer's size follows the publications. The object record's word 6 names the block's first row.
// - The builds: the render thread's commits post each new block's bend data build (TreeShapes::BuildBendData) to one background lane,
//   which keeps the LOD blocks' trunk cards. Crowns follow their block's trunk cards, so a crown built before them, or a tree-mod
//   crown whose block gains cards, is built again, as the engine draws' BendWeights does.
// - The buffer (t99): rows 0-4 the frame's TreeWindCB, latched by the depth commit, so the Z-prepass and the colour pass read the same
//   frame's wind. Then each block: a header row whose x is the vertex count once the bend data is in, 0 before, then the data. A block
//   is zeroed when a shape takes it and whenever the buffer moves to a new version, so a shape reads only its own data or stays still.
// The shapes never cast (decision 321), so only the Lighting stages sway them.

// TreeWindScene.h first, because volk must precede every Vulkan header.
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeLodWind.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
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
#include "RenderGraph/Async/Lanes.h"
#include "Snapshot/EngineReads.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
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
		// The bend data is four halves a vertex, so a row holds two vertices.
		constexpr std::uint32_t kVertexBytes = 8;
		// Most bend data bytes the commits send in one commit. The rest goes in the next ones.
		constexpr std::size_t kUploadBudget = 8u << 20;
		// Most copies the capture keeps. Past it, the copies no resident shape took are dropped.
		constexpr std::size_t kMaxCopies = 8192;

		/** @brief A tree shape as its capture copied it. Immutable once made; publications and builds share it. */
		struct ShapeCopy
		{
			const void* geometry = nullptr;
			const void* vertexBuffer = nullptr;
			std::uint32_t vertexCount = 0;
			TreeShapes::ShapeFacts facts;  // worldScale is the shape's own
			std::uint64_t blockKey = 0;
			std::vector<RE::NiPoint3> positions;
			std::vector<std::uint16_t> indices;  // empty without a CPU index copy
		};

		/** @brief Rows a shape's block takes: the header row and its vertices, two a row. */
		std::uint32_t BlockRows(std::uint32_t a_vertexCount) { return 1u + (a_vertexCount + 1u) / 2u; }

		// ---- The capture's copies, by geometry. Capturing threads add, the scene lane claims and releases.

		struct CopyEntry
		{
			std::shared_ptr<const ShapeCopy> copy;
			bool claimed = false;  // a resident shape took it
		};

		struct CopyStore
		{
			std::mutex lock;
			std::unordered_map<const void*, CopyEntry> entries;
			std::atomic<std::size_t> size = 0;  // entries.size(), read without the lock by every resident's listing
			std::atomic<std::uint64_t> copied = 0, dropped = 0;
		};

		CopyStore& Copies()
		{
			static CopyStore store;
			return store;
		}

		/** @brief a_geometry's copy if its vertex buffer and count are a_vertexBuffer's and a_vertexCount, and marks it taken. */
		std::shared_ptr<const ShapeCopy> ClaimCopy(const void* a_geometry, const void* a_vertexBuffer, std::uint32_t a_vertexCount)
		{
			auto& store = Copies();
			std::scoped_lock guard(store.lock);
			const auto it = store.entries.find(a_geometry);
			if (it == store.entries.end() || it->second.copy->vertexBuffer != a_vertexBuffer || it->second.copy->vertexCount != a_vertexCount)
				return nullptr;
			it->second.claimed = true;
			return it->second.copy;
		}

		/** @brief Drops a_geometry's copy. */
		void ReleaseCopy(const void* a_geometry)
		{
			auto& store = Copies();
			if (!store.size.load(std::memory_order_relaxed))
				return;
			std::scoped_lock guard(store.lock);
			store.entries.erase(a_geometry);
			store.size.store(store.entries.size(), std::memory_order_relaxed);
		}

		bool HasCopies() { return Copies().size.load(std::memory_order_relaxed) != 0; }

		// ---- The family: a block of rows per resident tree shape. Scene lane.

		Api::TableFamilyId lodFamily;           // install
		Api::CoordinatorComponentId lodComponent;  // install
		Api::SceneResourcesId lodSceneId;          // install

		struct ListedShape
		{
			std::shared_ptr<const ShapeCopy> copy;
			std::uint32_t rows = 0;
			std::uint32_t generation = 0;  // new for every listing, so the render thread tells a block's new shape from its last
		};

		/**
		 * @brief The family's columns: the listed shapes by their block's first row, the free row ranges, the ranges retired until no
		 * publication names them, and the rows in use. Each object's reference (objectRow) is its block's first row.
		 */
		struct LodWindColumns
		{
			std::map<std::uint32_t, ListedShape> shapes;
			std::map<std::uint32_t, std::uint32_t> free;      // first row -> rows
			std::map<std::uint32_t, std::uint32_t> retiring;  // first row -> rows
			std::uint32_t end = kLodWindRows;
			std::uint32_t generations = 0;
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
				if (a->first != b->first || a->second.copy != b->second.copy || a->second.rows != b->second.rows || a->second.generation != b->second.generation)
					return false;
			return true;
		}

		// The generations go on, so a block taken after a clear is never mistaken for one taken before.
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

		std::shared_ptr<void> MakeLodComponent() { return std::make_shared<int>(0); }

		/** @brief A slot's block given back, if it has one. */
		void UnlistShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			// Every other resident passes here, so it only reads until a block is found.
			if (const auto* found = tables.families.Find(lodFamily); !found || found->RowOf(a_slot) == Extensions::kNoFamilyRow)
				return;
			auto& family = tables.families.Mutable(lodFamily);
			auto& columns = *static_cast<LodWindColumns*>(family.columns.get());
			auto& current = family.objectRow[a_slot];
			if (const auto it = columns.shapes.find(current); it != columns.shapes.end()) {
				columns.retiring[current] = it->second.rows;
				columns.shapes.erase(it);
				tables.Retire(SceneTables::kRetiredFamilyRow, current, lodFamily.index);
			}
			current = Extensions::kNoFamilyRow;
			family.NoteWrite();
			a_context.NoteTouched(a_slot);
		}

		/** @brief A resident's block: taken for a tree shape the capture copied, given back for anything else. */
		void ListShape(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			std::shared_ptr<const ShapeCopy> copy;
			if (geometry && HasCopies()) {
				// The copy must be of the shape the mirror holds: same vertex buffer and count.
				const auto leaf = a_context.Mirror().Leaf(geometry);
				if (leaf.geometry)
					copy = ClaimCopy(geometry, leaf.geometry->vertexBuffer, leaf.geometry->vertexCount);
			}
			if (!copy) {
				UnlistShape(a_context, a_slot);
				return;
			}
			auto& family = tables.families.Mutable(lodFamily);
			auto& columns = *static_cast<LodWindColumns*>(family.columns.get());
			if (family.objectRow.size() <= a_slot) {
				family.NoteWrite();
				family.objectRow.resize(std::size_t(a_slot) + 1, Extensions::kNoFamilyRow);
			}
			if (const std::uint32_t current = family.objectRow[a_slot]; current != Extensions::kNoFamilyRow) {
				if (const auto it = columns.shapes.find(current); it != columns.shapes.end() && it->second.copy == copy)
					return;
				UnlistShape(a_context, a_slot);
			}
			const std::uint32_t rows = BlockRows(copy->vertexCount);
			const std::uint32_t first = AllocateRange(columns, rows);
			columns.shapes[first] = { copy, rows, ++columns.generations };
			family.objectRow[a_slot] = first;
			family.NoteWrite();
			a_context.NoteTouched(a_slot);
		}

		/** @brief A slot's object is reset, after it left: its geometry's copy goes with it. */
		void ReleaseSlot(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			const auto& tables = a_context.tables;
			if (const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr)
				ReleaseCopy(geometry);
		}

		// ---- The builds. Posted and taken by the render thread; run one at a time on a background lane, which alone touches blocks.

		struct BuildJob
		{
			std::uint64_t id = 0;
			std::uint32_t epoch = 0;
			std::uint32_t first = 0, generation = 0;
			Kind kind = Kind::None;
			bool treeModSupport = false;
			std::shared_ptr<const ShapeCopy> copy;
		};

		struct BuildResult
		{
			std::uint64_t id = 0;
			std::uint32_t epoch = 0;
			std::uint32_t first = 0, generation = 0;
			std::uint64_t blockKey = 0;
			std::uint32_t blockGeneration = 0;  // the block's generation after this build
			TreeShapes::Built built = TreeShapes::Built::Still;
			std::vector<std::uint16_t> data;
		};

		using BuildLane = RenderGraph::Frame::JobLane<std::function<void()>>;

		/** @brief A listed block as the render thread follows it. */
		struct Block
		{
			std::uint32_t generation = 0;
			std::uint32_t rows = 0;
			std::shared_ptr<const ShapeCopy> copy;
			std::uint64_t pendingJob = 0;  // the build in flight, 0 for none
			bool built = false;            // a build has finished for this listing
			bool crown = false;
			bool waitsForCards = false;   // a crown built before its LOD block had trunk cards
			std::uint32_t blockGeneration = 0;
			std::vector<std::uint16_t> data;  // empty: still
			bool sent = false;                // the version filled holds its current header and data
		};

		/** @brief The render thread's state, and the lane's blocks. */
		struct RenderState
		{
			std::unordered_map<std::uint32_t, Block> blocks;               // by first row
			std::unordered_map<std::uint64_t, std::uint32_t> blockGenerations;  // the latest generation each LOD block reported
			std::unordered_map<std::uint64_t, std::uint32_t> blockUsers;        // listed shapes per LOD block
			std::uint64_t seenStamp = ~0ull;
			const void* seenColumns = nullptr;
			const void* filledVersion = nullptr;  // the version the blocks were last sent into, with its serial
			std::uint64_t filledSerial = 0;
			std::uint64_t nextJob = 1;
			std::uint32_t epoch = 0;  // moved when the tree-mod setting changes, so builds already posted are dropped
			bool treeModSupport = true;

			std::mutex resultsLock;
			std::vector<BuildResult> results;

			std::unordered_map<std::uint64_t, TreeShapes::Block> laneBlocks;  // the lane's alone: each LOD block's trunk cards

			// Declared last, so it finishes its queue before the members it touches are destroyed.
			std::unique_ptr<BuildLane> lane;
			BuildLane& Lane()
			{
				// Builds are long CPU work, so they run in the scheduler's background arena.
				if (!lane)
					lane = std::make_unique<BuildLane>(RenderGraph::Frame::LaneDesc{ "tree LOD wind bend data", RenderGraph::Frame::Executor::Background },
						[](std::function<void()>& a_job) { a_job(); });
				return *lane;
			}
		};

		RenderState& State()
		{
			static RenderState state;
			return state;
		}

		struct Stats
		{
			std::atomic<std::uint32_t> listed = 0, ready = 0, still = 0, waiting = 0, building = 0, rows = 0;
			std::atomic<std::uint64_t> builds = 0, rebuilds = 0, sentBytes = 0, deferred = 0;
		};

		Stats& Counters()
		{
			static Stats stats;
			return stats;
		}

		BuildResult Build(RenderState& a_state, const BuildJob& a_job)
		{
			ZoneScopedN("TreeWind::BuildLodBendData");
			const auto& copy = *a_job.copy;
			TreeShapes::ShapeData shape;
			shape.positions = reinterpret_cast<const std::uint8_t*>(copy.positions.data());
			shape.stride = sizeof(RE::NiPoint3);
			shape.vertexCount = copy.vertexCount;
			shape.indices = copy.indices.empty() ? nullptr : copy.indices.data();
			shape.triangleCount = copy.facts.triangleCount;
			shape.worldScale = copy.facts.worldScale;
			shape.treeName = copy.facts.treeName;
			auto& block = a_state.laneBlocks[copy.blockKey];
			BuildResult result;
			result.id = a_job.id;
			result.epoch = a_job.epoch;
			result.first = a_job.first;
			result.generation = a_job.generation;
			result.blockKey = copy.blockKey;
			// Keyed by vertex buffer, as the engine draws' builds are, so a shape copied again adds its trunk cards once.
			result.built = TreeShapes::BuildBendData(block, copy.vertexBuffer, shape, a_job.kind, a_job.treeModSupport, result.data);
			if (result.built != TreeShapes::Built::Data)
				result.data.clear();
			result.blockGeneration = block.generation;
			return result;
		}

		/** @brief Posts a block's build, or leaves it still when the settings do not make it a tree shape. */
		void PostBuild(RenderState& a_state, std::uint32_t a_first, Block& a_block)
		{
			// Classified again with the real settings and the shape's own scale.
			const Kind kind = TreeShapes::Classify(a_block.copy->facts, a_state.treeModSupport);
			a_block.crown = kind == Kind::Crown;
			if (kind == Kind::None) {
				a_block.built = true;
				a_block.data.clear();
				return;
			}
			BuildJob job{ a_state.nextJob++, a_state.epoch, a_first, a_block.generation, kind, a_state.treeModSupport, a_block.copy };
			a_block.pendingJob = job.id;
			++Counters().builds;
			a_state.Lane().Post([&a_state, job = std::move(job)] {
				auto result = Build(a_state, job);
				std::scoped_lock guard(a_state.resultsLock);
				a_state.results.push_back(std::move(result));
			});
		}

		/** @brief Drops the lane's LOD block once no listed shape is in it. Builds posted later run after this. */
		void ReleaseLodBlock(RenderState& a_state, std::uint64_t a_blockKey)
		{
			const auto it = a_state.blockUsers.find(a_blockKey);
			if (it == a_state.blockUsers.end() || --it->second)
				return;
			a_state.blockUsers.erase(it);
			a_state.blockGenerations.erase(a_blockKey);
			if (a_state.lane)
				a_state.lane->Post([&a_state, a_blockKey] { a_state.laneBlocks.erase(a_blockKey); });
		}

		/** @brief Follows the adopted columns: new listings start still and are built, blocks no shape holds are dropped. */
		void Follow(RenderState& a_state, const LodWindColumns& a_columns, std::vector<std::uint32_t>& a_zero)
		{
			std::erase_if(a_state.blocks, [&](auto& a_entry) {
				const auto it = a_columns.shapes.find(a_entry.first);
				if (it != a_columns.shapes.end() && it->second.generation == a_entry.second.generation)
					return false;
				ReleaseLodBlock(a_state, a_entry.second.copy->blockKey);
				return true;
			});
			for (const auto& [first, shape] : a_columns.shapes) {
				auto [it, inserted] = a_state.blocks.try_emplace(first);
				if (!inserted)
					continue;
				auto& block = it->second;
				block.generation = shape.generation;
				block.rows = shape.rows;
				block.copy = shape.copy;
				++a_state.blockUsers[shape.copy->blockKey];
				// The rows may hold another shape's header from before: zero it until this one's data is in.
				a_zero.push_back(first);
			}
		}

		/** @brief Takes the finished builds. A result for a listing since dropped or built again is ignored. */
		void TakeResults(RenderState& a_state, std::vector<std::uint32_t>& a_zero)
		{
			std::vector<BuildResult> done;
			{
				std::scoped_lock guard(a_state.resultsLock);
				done.swap(a_state.results);
			}
			for (auto& result : done) {
				if (result.epoch != a_state.epoch)
					continue;
				// Results arrive in build order, so the last holds the LOD block's current generation.
				if (a_state.blockUsers.contains(result.blockKey))
					a_state.blockGenerations[result.blockKey] = result.blockGeneration;
				const auto it = a_state.blocks.find(result.first);
				if (it == a_state.blocks.end() || it->second.generation != result.generation || it->second.pendingJob != result.id)
					continue;
				auto& block = it->second;
				const bool had = !block.data.empty();
				block.pendingJob = 0;
				block.built = true;
				block.blockGeneration = result.blockGeneration;
				block.waitsForCards = result.built == TreeShapes::Built::Waiting;
				block.data = std::move(result.data);
				block.sent = false;
				if (had && block.data.empty())
					a_zero.push_back(result.first);
			}
		}

		/** @brief Posts every block not built yet, and crowns whose LOD block gained trunk cards since their build. Trunks first. */
		void PostBuilds(RenderState& a_state)
		{
			std::vector<std::uint32_t> trunks, crowns;
			for (auto& [first, block] : a_state.blocks) {
				if (block.pendingJob)
					continue;
				bool post = !block.built;
				if (!post && block.crown && (a_state.treeModSupport || block.waitsForCards)) {
					const auto it = a_state.blockGenerations.find(block.copy->blockKey);
					post = (it == a_state.blockGenerations.end() ? 0u : it->second) != block.blockGeneration;
					Counters().rebuilds += post;
				}
				if (post)
					(block.crown ? crowns : trunks).push_back(first);
			}
			for (const auto list : { &trunks, &crowns })
				for (const std::uint32_t first : *list)
					PostBuild(a_state, first, a_state.blocks[first]);
		}

		/** @brief The tree-mod setting changed: every block is built again from new LOD blocks, and stays still until then. */
		void Rebuild(RenderState& a_state, std::vector<std::uint32_t>& a_zero)
		{
			++a_state.epoch;
			a_state.blockGenerations.clear();
			if (a_state.lane)
				a_state.lane->Post([&a_state] { a_state.laneBlocks.clear(); });
			for (auto& [first, block] : a_state.blocks) {
				block.pendingJob = 0;
				block.built = false;
				block.waitsForCards = false;
				block.blockGeneration = 0;
				if (!block.data.empty())
					a_zero.push_back(first);
				block.data.clear();
				block.sent = false;
			}
		}

		// ---- The buffer. Setup and the commits on the render thread, the requirement on the snapshot builder.

		struct LodWindScene
		{
			Draws::Versioned rows;
		};

		constexpr std::uint32_t kInitialRows = 1u << 16;

		std::shared_ptr<void> LodSetup(const Api::SceneResourcesSetup& a_setup)
		{
			using org::services::GrowableContents;
			auto scene = std::make_shared<LodWindScene>();
			const std::uint32_t rows = a_setup.smallStart ? 64u : kInitialRows;
			// Zero-filled, so a new version's headers read as still until the commit sends their data.
			scene->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(rows, kRowBytes, "cs.dclf.tree-lod-wind"),
				{ .extent = { 0, kRowBytes, kRowBytes }, .contents = GrowableContents::Zero });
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

		/**
		 * @brief Every main commit: follows the adopted shapes, takes and posts builds, and sends what the adopted version lacks.
		 * The depth commit also latches the frame's wind, set in TreeWind::Reset like the engine draws' b3.
		 */
		void LodCommit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind == Api::CommitKind::Shadow)
				return;
			auto* scene = LodSceneOf(a_commit.scene);
			if (!scene || !scene->rows)
				return;
			const auto& treeWind = globals::features::treeWind;
			if (a_commit.kind == Api::CommitKind::Depth && a_commit.latched) {
				::TreeWind::WindCB wind{};
				if (treeWind.loaded)
					wind = treeWind.FrameWind();
				(*a_commit.latched)(scene->rows, &wind, sizeof(wind), 0);
			}

			auto& state = State();
			const auto& version = a_commit.adopted.Of(scene->rows);
			std::vector<std::uint32_t> zero;
			// A new version holds none of the blocks: each is sent again, and the ones without data are zeroed.
			if (version.version.get() != state.filledVersion || version.serial != state.filledSerial) {
				state.filledVersion = version.version.get();
				state.filledSerial = version.serial;
				for (auto& [first, block] : state.blocks) {
					block.sent = false;
					if (block.data.empty())
						zero.push_back(first);
				}
			}
			const auto* family = a_commit.tables.families.Find(lodFamily);
			const auto* columns = ColumnsOf(a_commit.tables);
			static const LodWindColumns kNone;
			if (!columns)
				columns = &kNone;
			if (columns != state.seenColumns || (family && family->stamp != state.seenStamp)) {
				state.seenColumns = columns;
				state.seenStamp = family ? family->stamp : ~0ull;
				Follow(state, *columns, zero);
			}
			if (treeWind.loaded && state.treeModSupport != treeWind.settings.TreeModSupport) {
				state.treeModSupport = treeWind.settings.TreeModSupport;
				Rebuild(state, zero);
			}
			TakeResults(state, zero);
			// The setting off posts no builds; the blocks built stay and read as still through Params.z.
			if (treeWind.loaded && treeWind.settings.Enabled)
				PostBuilds(state);

			const std::uint64_t units = version.units;
			const auto fits = [&](std::uint32_t a_first, std::uint32_t a_rows) { return std::uint64_t(a_first) + a_rows <= units; };
			for (const std::uint32_t first : zero) {
				const auto it = state.blocks.find(first);
				if (it == state.blocks.end() || !fits(first, 1) || !it->second.data.empty())
					continue;
				static constexpr std::uint32_t kZeroHeader[4]{};
				a_commit.uploads(scene->rows, kZeroHeader, sizeof(kZeroHeader), std::uint64_t(first) * kRowBytes);
			}
			std::size_t budget = kUploadBudget;
			std::uint32_t ready = 0, still = 0, waiting = 0, building = 0;
			for (auto& [first, block] : state.blocks) {
				building += block.pendingJob != 0;
				waiting += block.waitsForCards;
				if (block.data.empty()) {
					still += block.built && !block.waitsForCards;
					continue;
				}
				++ready;
				if (block.sent)
					continue;
				const std::size_t bytes = block.data.size() * sizeof(std::uint16_t);
				if (!fits(first, block.rows) || bytes > std::size_t(block.rows - 1) * kRowBytes) {
					++Counters().deferred;
					continue;
				}
				if (bytes > budget && budget != kUploadBudget)
					continue;
				budget -= std::min(bytes, budget);
				// The data first, then the header that lets the vertex stage read it.
				a_commit.uploads(scene->rows, block.data.data(), bytes, std::uint64_t(first + 1) * kRowBytes);
				const std::uint32_t header[4]{ block.copy->vertexCount, 0, 0, 0 };
				a_commit.uploads(scene->rows, header, sizeof(header), std::uint64_t(first) * kRowBytes);
				block.sent = true;
				Counters().sentBytes += bytes;
			}
			auto& stats = Counters();
			stats.listed = static_cast<std::uint32_t>(state.blocks.size());
			stats.ready = ready;
			stats.still = still;
			stats.waiting = waiting;
			stats.building = building;
			stats.rows = columns->end;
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
	}

	void CaptureLodShape(const void* a_geometry)
	{
		if (!a_geometry || !globals::features::treeWind.loaded || !Extensions::ObjectClassOn(Api::ObjectClass::LodObjects))
			return;
		const auto& geometry = *static_cast<const RE::BSGeometry*>(a_geometry);
		const auto& data = geometry.GetGeometryRuntimeData();
		const auto* property = data.shaderProperty.get();
		auto* renderer = data.rendererData;
		if (!property || !renderer || !renderer->rawVertexData || !renderer->vertexBuffer || data.skinInstance)
			return;
		const auto& shape = static_cast<const RE::BSTriShape&>(geometry).GetTrishapeRuntimeData();
		TreeShapes::ShapeFacts facts;
		facts.propertyFlags = property->flags.underlying();
		facts.subIndex = true;
		facts.triShape = true;
		facts.treeName = TreeShapes::IsTreeShapeName(geometry.name.c_str());
		facts.vertexCount = shape.vertexCount;
		facts.triangleCount = shape.triangleCount;
		// The widest classification: the build classifies again with the settings and the shape's scale.
		if (!facts.vertexCount || TreeShapes::Classify(facts, true) == Kind::None)
			return;
		// Positions must be full-precision floats at offset 0, as the engine draws' BendWeights reads them.
		auto& desc = renderer->vertexDesc;
		const std::uint32_t stride = desc.GetSize();
		if (stride < 16 || desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_TEXCOORD0) != 16)
			return;
		// Only object LOD: the shape's chain passes the LOD root. Its world is made from the locals, which the capture's attach has set,
		// since the world update may not have run yet.
		const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
		RE::NiTransform world;
		if (!tes || !tes->lodLandRoot || !ChainTransform(geometry, tes->lodLandRoot, world))
			return;

		auto& store = Copies();
		{
			std::scoped_lock guard(store.lock);
			if (const auto it = store.entries.find(a_geometry);
				it != store.entries.end() && it->second.copy->vertexBuffer == renderer->vertexBuffer && it->second.copy->vertexCount == facts.vertexCount)
				return;
		}
		auto copy = std::make_shared<ShapeCopy>();
		copy->geometry = a_geometry;
		copy->vertexBuffer = renderer->vertexBuffer;
		copy->vertexCount = facts.vertexCount;
		facts.worldScale = world.scale;
		copy->facts = facts;
		copy->blockKey = TreeShapes::BlockKey(world.translate.x, world.translate.y);
		copy->positions.resize(facts.vertexCount);
		const auto* raw = static_cast<const std::uint8_t*>(renderer->rawVertexData);
		for (std::uint32_t i = 0; i < facts.vertexCount; ++i) {
			const auto* f = reinterpret_cast<const float*>(raw + std::size_t(i) * stride);
			copy->positions[i] = { f[0], f[1], f[2] };
		}
		if (const auto* indices = reinterpret_cast<const std::uint16_t*>(renderer->rawIndexData))
			copy->indices.assign(indices, indices + std::size_t(facts.triangleCount) * 3);

		std::scoped_lock guard(store.lock);
		if (store.entries.size() >= kMaxCopies) {
			const auto before = store.entries.size();
			std::erase_if(store.entries, [](const auto& a_entry) { return !a_entry.second.claimed; });
			store.dropped += before - store.entries.size();
		}
		store.entries[a_geometry] = { std::move(copy), false };
		store.size.store(store.entries.size(), std::memory_order_relaxed);
		++store.copied;
	}

	std::string LodWindLine()
	{
		auto& stats = Counters();
		auto& store = Copies();
		std::size_t copies = 0;
		{
			std::scoped_lock guard(store.lock);
			copies = store.entries.size();
		}
		return fmt::format("[DCLF] tree LOD wind: {} object LOD tree shapes listed ({} copies kept, {} copied, {} dropped unclaimed): {} with bend data, "
						   "{} still, {} waiting for their block's trunks, {} building; {} builds, {} crown rebuilds, {} KiB sent, {} sends deferred "
						   "past the buffer; {} rows in use",
			stats.listed.load(), copies, store.copied.load(), store.dropped.load(), stats.ready.load(), stats.still.load(), stats.waiting.load(),
			stats.building.load(), stats.builds.load(), stats.rebuilds.load(), stats.sentBytes.load() / 1024, stats.deferred.load(), stats.rows.load());
	}

	void RegisterLodWind(Api::InstallContext& a_context)
	{
		lodFamily = a_context.RegisterTableFamily({ .name = "tree LOD wind blocks", .make = &MakeColumns, .assign = &AssignColumns, .same = &SameColumns,
			.clear = &ClearColumns, .recycle = &RecycleRange, .recordWord = kLodRecordWord, .recordTag = false, .rows = &ColumnRows });
		lodComponent = a_context.RegisterCoordinatorComponent({ .name = "tree-lod-wind",
			.make = &MakeLodComponent,
			.slots = { .released = &ReleaseSlot },
			.residency = { .resident = &ListShape, .left = &UnlistShape } });
		lodSceneId = a_context.RegisterSceneResources(
			{ .name = "tree-lod-wind", .setup = &LodSetup, .registerGraph = &LodRegisterGraph, .require = &LodRequire, .fit = &LodFit, .latched = &LodLatched });
		a_context.RegisterCommitHook({ .name = "tree-lod-wind", .commit = &LodCommit });
		a_context.RegisterFrameBinding({ .name = "tree LOD wind SRV", .textureRegister = kLodWindRegister, .select = &Select });
	}
}
