// Water's rows beside Core's:
// - the water row: a table family with one WaterObjectRow per resident water object, named by the object record's
//   kWaterRecordWord as tree wind's slot is. Written on the scene lane from the property record, so only on events.
//   Its GPU table is a scene resource read at t42 (Indirect::kObjectRowsRegister), as tree wind's tree rows are: the commits
//   upload the adopted publication's rows whenever they changed, and the fit holds back an object whose row is past the table.
// - the water material pool: a frame row set of one WaterMaterialRow per water material, read at t58. The WaterMaterial
//   shading field names each slot's row. Each row is Port::EvaluateMaterial with this frame's inputs, since fog, the water
//   lighting and the timer move every frame, plus the normal scroll's rate, which the draw applies up to the render's game time.
// - the frame row: a one-row frame row set read at t59, Port::TechniqueRows plus the frame inputs the shader needs.
// The material rows' inputs are Port::CaptureGameFrame, taken by the game half in the shading field's capture. The frame row
// holds the render's own values (the target size, the camera planes), so it is made per render from Port::CaptureFrame.
// Advanced Skin's material table (Integrations/AdvancedSkin/SkinMaterials.cpp) and the landscape seams' quad table
// (Features/Landscape/LandscapeSeams.cpp) are the models.

#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Commits.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CoordinatorComponents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameBindings.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameRowSets.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"
#include "Features/DrawcallLimitFix/Core/Extensions/SceneResources.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ShadingFields.h"
#include "Features/DrawcallLimitFix/Core/Extensions/TableFamilies.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Uploads.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Versioned.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/SceneBufferSet.h"
#include "Features/DrawcallLimitFix/Core/Runtime/KeptState.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/SceneMirror.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Tables.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterTrace.h"
#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include <ORGModuleServices/GrowableBufferTypes.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace DCLF::Features::Water::WaterScene
{
	namespace
	{
		// ---- The water row's table family.

		Api::TableFamilyId rowFamily;           // install
		Api::CoordinatorComponentId component;  // install

		/**
		 * @brief The family's columns: the rows, their free list and the generation counter the tags come from. contentEpoch moves at
		 * every row write, so a commit knows when the GPU table must be uploaded again.
		 */
		struct WaterRows
		{
			std::vector<WaterObjectRow> rows;
			std::vector<std::uint32_t> free;
			std::uint32_t generations = 0;
			std::uint64_t contentEpoch = 0;
		};

		std::shared_ptr<void> MakeRows() { return std::make_shared<WaterRows>(); }

		void AssignRows(void* a_to, const void* a_from)
		{
			*static_cast<WaterRows*>(a_to) = *static_cast<const WaterRows*>(a_from);
		}

		bool SameRows(const void* a_left, const void* a_right)
		{
			const auto& x = *static_cast<const WaterRows*>(a_left);
			const auto& y = *static_cast<const WaterRows*>(a_right);
			return x.generations == y.generations && x.free == y.free && x.rows.size() == y.rows.size() &&
			       (x.rows.empty() || std::memcmp(x.rows.data(), y.rows.data(), x.rows.size() * sizeof(WaterObjectRow)) == 0);
		}

		void ClearRows(void* a_columns)
		{
			auto& rows = *static_cast<WaterRows*>(a_columns);
			rows.rows.clear();
			rows.free.clear();
		}

		void RecycleRow(void* a_columns, std::uint32_t a_row)
		{
			static_cast<WaterRows*>(a_columns)->free.push_back(a_row);
		}

		std::shared_ptr<void> MakeRowsComponent() { return std::make_shared<int>(0); }

		std::uint32_t RowCount(const void* a_columns)
		{
			return static_cast<std::uint32_t>(static_cast<const WaterRows*>(a_columns)->rows.size());
		}

		/** @brief The row a water property record holds now. Pure. */
		WaterObjectRow RowOf(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf)
		{
			WaterObjectRow row;
			const auto& values = a_property.projected;
			row.cellX = std::bit_cast<std::int32_t>(values[kValueOffsets + 0]);
			row.cellY = std::bit_cast<std::int32_t>(values[kValueOffsets + 1]);
			row.flowX = std::bit_cast<std::int32_t>(values[kValueOffsets + 2]);
			row.flowY = std::bit_cast<std::int32_t>(values[kValueOffsets + 3]);
			row.plane = { values[kValuePlane + 0], values[kValuePlane + 1], values[kValuePlane + 2], values[kValuePlane + 3] };
			const auto classification = ClassifyLeaf(a_property, a_leaf);
			row.waterFlags = classification.waterFlags | ((a_property.feature & kFeatureGlobalCube) ? kRowGlobalCube : 0u);
			row.stencilBit = classification.stencilBit;
			row.surfaceDescriptor = classification.surfaceDescriptor;
			return row;
		}

		/** @brief A resident's row given back, if it has one. */
		void UnlistWater(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			// Every other resident passes here, so it only reads until a row is found.
			if (const auto* found = tables.families.Find(rowFamily); !found || found->RowOf(a_slot) == Extensions::kNoFamilyRow)
				return;
			auto& family = tables.families.Mutable(rowFamily);
			auto& current = family.objectRow[a_slot];
			family.NoteWrite();
			tables.Retire(SceneTables::kRetiredFamilyRow, current, rowFamily.index);
			current = Extensions::kNoFamilyRow;
			a_context.NoteTouched(a_slot);
		}

		/** @brief A resident's row: taken for a water object and kept up to date, given back for anything else. */
		void ListWater(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			const auto leaf = geometry ? a_context.Mirror().Leaf(geometry) : SceneCapture::LeafView{};
			const auto* property = SceneCapture::LeafView::Port(leaf.property);
			if (!property || property->port != kMaterialKindWater || !(property->feature & kFeatureCaptured)) {
				UnlistWater(a_context, a_slot);
				return;
			}
			auto& family = tables.families.Mutable(rowFamily);
			auto& rows = *static_cast<WaterRows*>(family.columns.get());
			if (family.objectRow.size() <= a_slot) {
				family.NoteWrite();
				family.objectRow.resize(std::size_t(a_slot) + 1, Extensions::kNoFamilyRow);
			}
			WaterObjectRow row = RowOf(*property, leaf);
			auto& current = family.objectRow[a_slot];
			if (current != Extensions::kNoFamilyRow && current < rows.rows.size()) {
				row.generation = rows.rows[current].generation;
				if (std::memcmp(&row, &rows.rows[current], sizeof(row)) == 0)
					return;
				rows.rows[current] = row;
				++rows.contentEpoch;
				family.NoteWrite();
				return;
			}
			std::uint32_t at;
			if (!rows.free.empty()) {
				at = rows.free.back();
				rows.free.pop_back();
			} else {
				at = static_cast<std::uint32_t>(rows.rows.size());
				rows.rows.emplace_back();
				family.rowTag.push_back(0);
			}
			row.generation = ++rows.generations;
			rows.rows[at] = row;
			++rows.contentEpoch;
			family.rowTag[at] = row.generation;
			current = at;
			family.NoteWrite();
			a_context.NoteTouched(a_slot);
		}

		// ---- The rows' GPU table at t42. Setup and the commits on the render thread, the requirement on the snapshot builder.

		Api::SceneResourcesId rowsScene;  // install
		constexpr std::uint32_t kInitialWaterRows = 256;

		/** @brief The rows' table, made once at setup. Commits write it on the render thread. */
		struct WaterRowsScene
		{
			Draws::Versioned rows;
			org::services::FilledContents<> filled;  // WaterRows::contentEpoch of the version last uploaded
			// The frame row (WaterFrameRow), one version that never grows. The depth commit latches it, so each run reads its own.
			Draws::Versioned frame;
		};

		/** @brief Render thread, in a depth commit. The frame row the run's water draws read. Defined with the frame inputs below. */
		WaterFrameRow CurrentFrameRow();

		const WaterRows* AdoptedRowsOf(const SceneTables& a_tables) { return a_tables.families.Columns<WaterRows>(rowFamily); }

		std::shared_ptr<void> SetupRowsScene(const Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<WaterRowsScene>();
			const std::uint32_t rows = a_setup.smallStart ? 4u : kInitialWaterRows;
			scene->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(rows, sizeof(WaterObjectRow), "cs.dclf.water-rows"),
				{ .extent = { 0, sizeof(WaterObjectRow), sizeof(WaterObjectRow) } });
			scene->frame = Draws::MakeVersioned(a_setup.StructuredBuffer(1, sizeof(WaterFrameRow), "cs.dclf.water-frame"),
				{ .extent = { 0, sizeof(WaterFrameRow), sizeof(WaterFrameRow) } });
			return scene;
		}

		void RegisterRowsGraph(const Api::SceneResourcesGraph& a_graph)
		{
			const auto& scene = a_graph.State<WaterRowsScene>();
			if (scene.rows)
				Draws::Register(a_graph.graph, org::ResourceIdentifier("cs.dclf.water-rows"), scene.rows);
			if (scene.frame)
				Draws::Register(a_graph.graph, org::ResourceIdentifier("cs.dclf.water-frame"), scene.frame);
		}

		void LatchedFrame(Api::SceneResourcesLatch& a_latch)
		{
			if (const auto& scene = a_latch.State<WaterRowsScene>(); scene.frame)
				a_latch.Latch(scene.frame, sizeof(WaterFrameRow));
		}

		void RequireRows(const Api::SceneResourcesRequirements& a_requirements)
		{
			const auto& scene = a_requirements.State<WaterRowsScene>();
			const auto* rows = AdoptedRowsOf(a_requirements.tables);
			if (scene.rows && rows)
				Draws::UnitGroup{}.Add(scene.rows).Require(a_requirements.build, rows->rows.size());
		}

		void FitRows(Api::SceneResourcesFit& a_fit)
		{
			const auto& scene = a_fit.State<WaterRowsScene>();
			if (scene.rows)
				a_fit.fit.familyRows[rowFamily.index] = static_cast<std::uint32_t>(std::min<std::uint64_t>(Draws::NamedUnits(a_fit.sealed, scene.rows), UINT32_MAX));
		}

		WaterRowsScene* RowsSceneOf(const Draws::SceneBuffers& a_scene) { return Extensions::SceneResourcesOf<WaterRowsScene>(a_scene, rowsScene); }

		/** @brief Every commit uploads the adopted rows into the version it writes, once per change of their contents. */
		void CommitRows(const Api::CommitContext& a_commit)
		{
			auto* scene = RowsSceneOf(a_commit.scene);
			if (scene && scene->frame && a_commit.kind == Api::CommitKind::Depth && a_commit.latched) {
				const WaterFrameRow frame = CurrentFrameRow();
				(*a_commit.latched)(scene->frame, &frame, sizeof(frame), 0);
			}
			const auto* rows = AdoptedRowsOf(a_commit.tables);
			if (!scene || !scene->rows || !rows)
				return;
			const auto& version = a_commit.adopted.Of(scene->rows);
			if (scene->filled.Since(version) == rows->contentEpoch || rows->rows.size() > version.units)
				return;
			if (!rows->rows.empty())
				a_commit.uploads(scene->rows, rows->rows.data(), rows->rows.size() * sizeof(WaterObjectRow), 0);
			scene->filled.Filled(version, rows->contentEpoch);
		}

		void SelectRows(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = RowsSceneOf(a_select.scene); scene && scene->rows)
				a_select.buffer = &scene->rows;
		}

		// ---- The frame inputs, the material pool and the frame row. Render thread, apart from the producers.

		/**
		 * @brief A pool row: the material it evaluates, how many member slots name it, and its normal scroll at the last kick (the
		 * engine writes it each update from the water clock, wrapped to [0, 1)).
		 */
		struct MaterialEntry
		{
			const void* material = nullptr;
			std::uint32_t users = 0;
			bool haveScroll = false;
			double scrollTime = 0.0;  // the game time of the kick that took scroll
			std::array<std::array<float, 4>, 2> scroll{};
		};

		/** @brief A slot's water material as last resolved. Row 0 means the slot is not a member. */
		struct MemberSlot
		{
			const RE::BSGeometry* geometry = nullptr;
			const RE::BSShaderProperty* property = nullptr;
			const void* material = nullptr;
			std::uint32_t row = 0;
			std::uint32_t at = 0;  // position in PoolState::members
		};

		struct PoolState
		{
			// Row 0 is no material. A slot naming it reads zeros.
			std::vector<MaterialEntry> rows = std::vector<MaterialEntry>(1);
			std::vector<std::uint32_t> freeRows;
			std::unordered_map<const void*, std::uint32_t> rowOf;
			std::vector<MemberSlot> slots;      // by slot
			std::vector<std::uint32_t> members;  // the slots with a row
			Port::FrameInputs frame;
			bool haveFrame = false;
			double gameTime = 0.0;  // the snapshot being built's game time at the capture
		};

		PoolState& Pool()
		{
			static PoolState state;
			return state;
		}

		std::uint32_t AcquireRow(PoolState& a_state, const void* a_material)
		{
			if (const auto it = a_state.rowOf.find(a_material); it != a_state.rowOf.end()) {
				++a_state.rows[it->second].users;
				return it->second;
			}
			std::uint32_t row;
			if (!a_state.freeRows.empty()) {
				row = a_state.freeRows.back();
				a_state.freeRows.pop_back();
			} else {
				row = static_cast<std::uint32_t>(a_state.rows.size());
				a_state.rows.emplace_back();
			}
			a_state.rows[row] = { a_material, 1 };
			a_state.rowOf.emplace(a_material, row);
			return row;
		}

		// No slot names a released row, so its stale bytes are never read. The pool never shrinks.
		void ReleaseRow(PoolState& a_state, std::uint32_t a_row)
		{
			if (!a_row || --a_state.rows[a_row].users)
				return;
			a_state.rowOf.erase(a_state.rows[a_row].material);
			a_state.rows[a_row] = {};
			a_state.freeRows.push_back(a_row);
		}

		/** @brief A property's water material now, or null when it is not a water property. */
		const void* WaterMaterialOf(const RE::BSShaderProperty* a_property)
		{
			if (!a_property || a_property->GetRTTI() != Extensions::MaterialPorts()[kMaterialKindWater].rtti)
				return nullptr;
			return a_property->material;
		}

		void PutRow(const Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot, std::uint32_t a_row)
		{
			float value[1];
			std::memcpy(value, &a_row, sizeof(a_row));
			a_capture.Put(a_slot, value);
		}

		/** @brief Brings a_slot's row up to date. Returns false when it is not a water member. */
		bool ResolveSlot(PoolState& a_state, const Api::ShadingFieldCapture& a_capture, std::uint32_t a_slot)
		{
			auto* geometry = a_slot < a_capture.objectGeometry.size() ? a_capture.objectGeometry[a_slot] : nullptr;
			const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			if (a_state.slots.size() <= a_slot)
				a_state.slots.resize(std::size_t(a_slot) + 1);
			auto& member = a_state.slots[a_slot];
			// The same water property keeps its type, so only its material can have changed.
			if (member.row && member.geometry == geometry && member.property == property && property && property->material == member.material)
				return true;
			const void* material = WaterMaterialOf(property);
			if (!material) {
				if (member.row) {
					ReleaseRow(a_state, member.row);
					const std::uint32_t moved = a_state.members.back();
					a_state.members[member.at] = moved;
					a_state.slots[moved].at = member.at;
					a_state.members.pop_back();
					member = {};
					PutRow(a_capture, a_slot, 0);
				}
				return false;
			}
			if (member.row && member.geometry == geometry && member.material == material) {
				member.property = property;
				return true;
			}
			const std::uint32_t row = AcquireRow(a_state, material);
			if (member.row)
				ReleaseRow(a_state, member.row);
			else {
				member.at = static_cast<std::uint32_t>(a_state.members.size());
				a_state.members.push_back(a_slot);
			}
			member.geometry = geometry;
			member.property = property;
			member.material = material;
			member.row = row;
			PutRow(a_capture, a_slot, row);
			return true;
		}

		void CaptureMaterials(Api::ShadingFieldCapture& a_capture)
		{
			auto& state = Pool();
			state.frame = Port::CaptureGameFrame();
			state.haveFrame = true;
			const auto& building = Snapshot::Building();
			state.gameTime = building ? building->gameTime : 0.0;
			for (const auto slot : a_capture.changedObjects)
				ResolveSlot(state, a_capture, slot);
			// A material swap or a reused slot shows here even when its shading was not published again. A slot that leaves takes
			// the last member's place, which this backward walk has already seen.
			for (std::size_t i = state.members.size(); i-- > 0;)
				ResolveSlot(state, a_capture, state.members[i]);
		}

		Api::FrameRowSetId materialPool;  // install

		struct MaterialTableInput
		{
			std::vector<std::pair<std::uint32_t, WaterMaterialRow>> rows;
			std::uint32_t count = 0;
		};

		WaterMaterialRow GpuRowOf(const Port::MaterialRow& a_row)
		{
			WaterMaterialRow out;
			const auto copy = [](const Port::Row& a_from, std::array<float, 4>& a_to) {
				for (std::uint32_t c = 0; c < 4; ++c)
					a_to[c] = (a_from.written & (1u << c)) ? a_from.v[c] : 0.0f;
			};
			for (std::size_t r = 0; r < out.vs.size(); ++r)
				copy(a_row.vs[r], out.vs[r]);
			for (std::size_t r = 0; r < out.ps.size(); ++r)
				copy(a_row.ps[r], out.ps[r]);
			return out;
		}

		// The producers run one at a time in frame order.
		KeptWholeArray<WaterMaterialRow> producedMaterials;

		// A longer gap between two kicks (a load, a long pause) gives no scroll rate: the render then draws the capture's scroll.
		constexpr double kMaxScrollGap = 0.5;

		/**
		 * @brief The normal scroll's change a game second since a_entry's last kick, and a_entry takes this kick's scroll. The scroll
		 * wraps at 1, so each change is taken the short way round. Zero for a new row, a long gap, or game time that did not advance.
		 */
		void ScrollRate(MaterialEntry& a_entry, double a_gameTime, const Port::MaterialRow& a_row, WaterMaterialRow& a_out)
		{
			const double gap = a_gameTime - a_entry.scrollTime;
			const bool rated = a_entry.haveScroll && gap > 0.0 && gap <= kMaxScrollGap;
			for (std::size_t r = 0; r < 2; ++r) {
				const auto& scroll = a_row.vs[3 + r].v;
				for (std::size_t c = 0; c < 4; ++c) {
					const float change = scroll[c] - a_entry.scroll[r][c];
					a_out.scrollRate[r][c] = rated ? static_cast<float>((change - std::round(change)) / gap) : 0.0f;
					a_entry.scroll[r][c] = scroll[c];
				}
			}
			a_entry.scrollTime = a_gameTime;
			a_entry.haveScroll = true;
		}

		/** @brief Game half, in the kick: the pool's materials as it read them, for the diagnostic capture's water record. */
		void TraceKick(const PoolState& a_state, const MaterialTableInput& a_input)
		{
			std::vector<std::uint32_t> flowing(a_state.rows.size()), tiles(a_state.rows.size());
			const auto* lodRoot = a_state.frame.waterLodRoot;
			for (const auto slot : a_state.members) {
				const auto& member = a_state.slots[slot];
				if (static_cast<const RE::BSWaterShaderProperty*>(member.property)->waterFlags.any(RE::BSWaterShaderProperty::WaterFlag::kEnableFlowmap))
					++flowing[member.row];
				for (const RE::NiAVObject* at = member.geometry; at && lodRoot; at = at->parent)
					if (at == lodRoot) {
						++tiles[member.row];
						break;
					}
			}
			std::vector<Trace::KickMaterial> materials;
			materials.reserve(a_input.rows.size());
			for (const auto& [at, row] : a_input.rows)
				materials.push_back({ .row = at,
					.material = static_cast<const RE::BSWaterShaderMaterial*>(a_state.rows[at].material),
					.members = a_state.rows[at].users,
					.flowMembers = flowing[at],
					.tileMembers = tiles[at],
					.scroll = { row.vs[3], row.vs[4] } });
			Trace::OnKick(a_state.gameTime, a_state.frame.timer, materials);
		}

		/**
		 * @brief Game half, right after this frame's capture: every live row, evaluated with this frame. The material's writer is
		 * TESWaterSystem::Update (SWF_HOOK_WATER_NORMALS_UPDATE), on the main thread, which runs the kick too: the kick is the
		 * material's write point. CaptureMaterials has just resolved each row's material through its kept geometry's property.
		 */
		// Game half: the material rows made so far, posted to the revisions on the render thread. The rows only grow.
		std::atomic<std::uint32_t> materialRows{ 0 };

		Api::FrameValueInput KickMaterials(const Api::FrameRowSetKick&)
		{
			const Engine::LiveReads::HookScope hook;
			auto& state = Pool();
			const auto count = static_cast<std::uint32_t>(state.rows.size());
			materialRows.store(count, std::memory_order_release);
			auto input = std::make_shared<MaterialTableInput>();
			input->count = count;
			if (state.haveFrame)
				for (std::uint32_t r = 1; r < count; ++r)
					if (const auto* material = static_cast<const RE::BSWaterShaderMaterial*>(state.rows[r].material)) {
						const auto rows = Port::EvaluateMaterial(Port::BytesOf(*material), state.frame);
						auto& [at, row] = input->rows.emplace_back(r, GpuRowOf(rows));
						ScrollRate(state.rows[r], state.gameTime, rows, row);
					}
			if (state.haveFrame && Trace::Active())
				TraceKick(state, *input);
			return { std::move(input) };
		}

		void SampleMaterials(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(producedMaterials);
			auto& rows = producedMaterials.Mutable();
			const auto* input = a_producer.Input<MaterialTableInput>();
			const std::uint32_t count = input ? input->count : 0u;
			if (rows.size() < count) {
				const std::size_t first = rows.size();
				rows.resize(count, WaterMaterialRow{});
				producedMaterials.MarkRange(first, count - first);
			}
			if (input)
				for (const auto& [at, row] : input->rows) {
					Trace::OnProduced(at, { row.vs[3], row.vs[4] });
					if (at >= rows.size() || std::memcmp(&rows[at], &row, sizeof(row)) == 0)
						continue;
					rows[at] = row;
					producedMaterials.Mark(at);
				}
		}

		void SendMaterials(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(producedMaterials);
		}

		void SelectMaterials(Api::FrameBindingSelect& a_select)
		{
			if (a_select.renderThread)
				a_select.index = FrameValues::Get().RowSetIndex(materialPool);
		}

		std::array<float, 4> Float4(const Port::Row& a_row)
		{
			std::array<float, 4> out{};
			for (std::uint32_t c = 0; c < 4; ++c)
				out[c] = (a_row.written & (1u << c)) ? a_row.v[c] : 0.0f;
			return out;
		}

		std::array<float, 4> Bits(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z, std::uint32_t a_w)
		{
			return { std::bit_cast<float>(a_x), std::bit_cast<float>(a_y), std::bit_cast<float>(a_z), std::bit_cast<float>(a_w) };
		}

		/** @brief The frame row. a_toPresent is the game seconds from the material rows' ticket to the render's presentation time. */
		WaterFrameRow FrameRowOf(const Port::FrameInputs& a_frame, float a_toPresent)
		{
			using enum FrameRowEntry;
			WaterFrameRow out;
			auto at = [&](FrameRowEntry a_entry) -> std::array<float, 4>& { return out.rows[static_cast<std::size_t>(a_entry)]; };
			// With the Depth bit, so VPOSOffset is written. The other rows do not depend on the descriptor.
			const auto technique = Port::EvaluateTechnique(Port::Flag::kDepth, a_frame);
			at(QPosAdjust) = Float4(technique.qPosAdjust);
			at(VposOffset) = Float4(technique.vposOffset);
			at(PosAdjust) = Float4(technique.posAdjust);
			at(CameraData) = Float4(technique.cameraData);
			at(SunDir) = Float4(technique.sunDir);
			at(SunColor) = Float4(technique.sunColor);
			at(ProjData) = { a_frame.proj00, a_frame.proj11, 0.0f, 0.0f };
			at(PreviousPosAdjust) = { a_frame.previousPosAdjust[0], a_frame.previousPosAdjust[1], a_frame.previousPosAdjust[2], a_frame.invFrameBufferRange };
			at(Eye) = { a_frame.eyePosition[0], a_frame.eyePosition[1], a_frame.eyePosition[2], a_frame.timer };
			const auto& uw = a_frame.unifiedWater;
			at(Flowmap) = { static_cast<float>(a_frame.flowmapSize), a_frame.meshFlowCellOffset[0], a_frame.meshFlowCellOffset[1], uw.active ? 1.0f : 0.0f };
			at(UnifiedWaterFlow) = { static_cast<float>(uw.width), static_cast<float>(uw.height), static_cast<float>(uw.offsetX), static_cast<float>(uw.offsetY) };
			at(DisplacementOffset) = a_frame.displacementOffset;
			at(WaterLighting) = a_frame.waterLighting;
			at(Flags) = Bits(a_frame.cameraUnderwater, a_frame.interior, a_frame.rawWater, a_frame.linearLighting);
			for (std::size_t r = 0; r < 4; ++r)
				for (std::size_t c = 0; c < 4; ++c)
					out.rows[static_cast<std::size_t>(ViewProj0) + r][c] = a_frame.viewProj[r * 4 + c];
			at(Presentation) = { a_toPresent, 0.0f, 0.0f, 0.0f };
			return out;
		}

		/**
		 * @brief From the frame camera's capture, at the render's game time (PresentationClock::Frame::gameTime), which lies
		 * between the ticket's previous capture and its own, so the material rows' scroll rate times the gap lerps the last two
		 * captures' scrolls.
		 */
		WaterFrameRow CurrentFrameRow()
		{
			const double toPresent = Snapshot::PresentationClock::Current().gameTime - FrameGlobals::Current().gameTime;
			const auto seconds = static_cast<float>(std::clamp(toPresent, -kMaxScrollGap, 0.0));
			const auto frame = Port::CaptureFrame();
			Trace::OnRender(frame.timer, seconds);
			return FrameRowOf(frame, seconds);
		}

		void SelectFrame(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = RowsSceneOf(a_select.scene); scene && scene->frame)
				a_select.buffer = &scene->frame;
		}
	}

	PoolSizes CurrentPoolSizes()
	{
		const auto& state = Pool();
		return { static_cast<std::uint32_t>(state.rowOf.size()), static_cast<std::uint32_t>(state.members.size()), state.haveFrame && state.frame.cameraUnderwater };
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		rowFamily = a_context.RegisterTableFamily({ .name = "water rows", .make = &MakeRows, .assign = &AssignRows, .same = &SameRows, .clear = &ClearRows,
			.recycle = &RecycleRow, .recordWord = kWaterRecordWord, .rows = &RowCount });
		component = a_context.RegisterCoordinatorComponent({ .name = "water-rows", .make = &MakeRowsComponent, .residency = { .resident = &ListWater, .left = &UnlistWater } });
		rowsScene = a_context.RegisterSceneResources(
			{ .name = "water-rows", .setup = &SetupRowsScene, .registerGraph = &RegisterRowsGraph, .require = &RequireRows, .fit = &FitRows, .latched = &LatchedFrame });
		a_context.RegisterCommitHook({ .name = "water-rows", .commit = &CommitRows });
		a_context.RegisterFrameBinding({ .name = "water object rows SRV", .textureRegister = Indirect::kObjectRowsRegister, .select = &SelectRows });
		materialPool = a_context.RegisterFrameRowSet(
			{ .name = "water-materials", .stride = sizeof(WaterMaterialRow), .kick = &KickMaterials, .sample = &SampleMaterials, .send = &SendMaterials,
				.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; },
				.postRows = [] { return materialRows.load(std::memory_order_acquire); } });
		a_context.RegisterFrameBinding({ .name = "water frame row SRV", .textureRegister = kFrameRowRegister, .select = &SelectFrame });
		a_context.RegisterFrameBinding({ .name = "water materials SRV", .textureRegister = kMaterialPoolRegister, .select = &SelectMaterials });
		a_context.RegisterShadingField(
			{ .name = "water material", .field = Api::ShadingRowField::WaterMaterial, .capture = &CaptureMaterials, .rowsOf = materialPool, .rowWord = 0 });
	}
}
