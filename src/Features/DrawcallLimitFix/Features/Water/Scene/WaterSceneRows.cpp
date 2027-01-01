// Water's rows beside Core's:
// - the water row (t42): one WaterObjectRow per resident water object, written on the scene lane from the property record.
// - the frame row (t59): made per render, because it holds the render's own values (the target size, the camera planes) and what moves
//   every frame of the materials' values (fog, water lighting, SSR).

#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ORGModuleServices/GrowableBufferTypes.h>

#include <cstring>
#include <memory>
#include <vector>

namespace DCLF::Features::Water::WaterScene
{
	namespace
	{
		Api::TableFamilyId rowFamily;           // install
		Api::CoordinatorComponentId component;  // install

		/** @brief contentEpoch moves at every row write, so a commit knows when to upload the GPU table again. The tags come from the generation counter. */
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

		// The component's state is in the pool, so this only has to be not null.
		std::shared_ptr<void> MakeRowsComponent() { return std::make_shared<int>(0); }

		std::uint32_t RowCount(const void* a_columns)
		{
			return static_cast<std::uint32_t>(static_cast<const WaterRows*>(a_columns)->rows.size());
		}

		/** @brief Pure. */
		WaterObjectRow RowOf(const SceneCapture::PropertyRecord& a_property)
		{
			WaterObjectRow row;
			const auto& values = a_property.projected;
			row.plane = { values[kValuePlane + 0], values[kValuePlane + 1], values[kValuePlane + 2], values[kValuePlane + 3] };
			row.waterFlags = (a_property.feature & kFeatureFlagsMask) | ((a_property.feature & kFeatureGlobalCube) ? kRowGlobalCube : 0u);
			return row;
		}

		void UnlistWater(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			// Every other resident passes here, so only read until a row is found.
			if (const auto* found = tables.families.Find(rowFamily); !found || found->RowOf(a_slot) == Extensions::kNoFamilyRow)
				return;
			auto& family = tables.families.Mutable(rowFamily);
			auto& current = family.objectRow[a_slot];
			family.NoteWrite();
			tables.Retire(LiveTables::kRetiredFamilyRow, current, rowFamily.index);
			current = Extensions::kNoFamilyRow;
		}

		/** @brief Takes or updates a water object's row, and gives back anything else's. */
		void ListWater(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			const auto* property = geometry ? SceneCapture::LeafView::Port(a_context.Mirror().Leaf(geometry).property) : nullptr;
			if (!property || property->port != kMaterialKindWater) {
				UnlistWater(a_context, a_slot);
				return;
			}
			auto& family = tables.families.Mutable(rowFamily);
			auto& rows = *static_cast<WaterRows*>(family.columns.get());
			if (family.objectRow.size() <= a_slot) {
				family.NoteWrite();
				family.objectRow.resize(std::size_t(a_slot) + 1, Extensions::kNoFamilyRow);
			}
			const WaterObjectRow row = RowOf(*property);
			auto& current = family.objectRow[a_slot];
			if (current != Extensions::kNoFamilyRow && current < rows.rows.size()) {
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
			rows.rows[at] = row;
			++rows.contentEpoch;
			family.rowTag[at] = ++rows.generations;
			current = at;
			family.NoteWrite();
		}

		// Setup and the commits run on the render thread, the requirement on the snapshot builder.

		Api::SceneResourcesId rowsScene;  // install
		constexpr std::uint32_t kInitialWaterRows = 256;

		struct WaterRowsScene
		{
			Draws::Versioned rows;
			org::services::FilledContents<> filled;  // WaterRows::contentEpoch of the version last uploaded
			// One version that never grows. The depth commit latches it, so each run reads its own.
			Draws::Versioned frame;
		};

		/** @brief Render thread, in a depth commit. */
		WaterFrameRow CurrentFrameRow()
		{
			using enum FrameRowEntry;
			const auto frame = Port::CaptureFrame();
			WaterFrameRow out;
			auto at = [&](FrameRowEntry a_entry) -> std::array<float, 4>& { return out.rows[static_cast<std::size_t>(a_entry)]; };
			// The Depth bit makes VPOSOffset written. The other rows do not depend on the descriptor.
			const auto technique = Port::EvaluateTechnique(Port::Flag::kDepth, frame);
			at(Frame) = { frame.invFrameBufferRange, frame.timer, frame.interior ? 1.0f : 0.0f, frame.unifiedWater ? 1.0f : 0.0f };
			at(VposOffset) = technique.vposOffset;
			at(CameraData) = technique.cameraData;
			at(SunDir) = technique.sunDir;
			at(SunColor) = technique.sunColor;
			const auto material = Port::EvaluateMaterialFrame(frame);
			at(Lighting) = material.lighting;
			at(Fog) = material.fog;
			at(FogNearColor) = { frame.fogNearColor[0], frame.fogNearColor[1], frame.fogNearColor[2], 0.0f };
			at(FogFarColor) = { frame.fogFarColor[0], frame.fogFarColor[1], frame.fogFarColor[2], 0.0f };
			at(Ssr) = material.ssr;
			const auto& flow = frame.flow;
			at(Flow) = { static_cast<float>(flow.width), static_cast<float>(flow.height), static_cast<float>(flow.offsetX), static_cast<float>(flow.offsetY) };
			return out;
		}

		const WaterRows* AdoptedRowsOf(const SceneTables& a_tables) { return a_tables.families.Columns<WaterRows>(rowFamily); }

		std::shared_ptr<void> SetupRowsScene(Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<WaterRowsScene>();
			const std::uint32_t rows = kInitialWaterRows;
			scene->rows = Draws::MakeVersioned(a_setup.StructuredBuffer(rows, sizeof(WaterObjectRow), "cs.dclf.water-rows"),
				{ .extent = { 0, sizeof(WaterObjectRow), sizeof(WaterObjectRow) } });
			// Water.hlsl reads it as StructuredBuffer<float4>, and the view's stride must be the shader's.
			constexpr std::uint32_t kFrameRowBytes = sizeof(WaterFrameRow) / kFrameRows;
			scene->frame = Draws::MakeVersioned(a_setup.StructuredBuffer(kFrameRows, kFrameRowBytes, "cs.dclf.water-frame"),
				{ .extent = { 0, kFrameRowBytes, kFrameRowBytes } });
			a_setup.PerFamily(rowFamily, { scene->rows });
			a_setup.Latched(scene->frame, sizeof(WaterFrameRow));
			return scene;
		}

		WaterRowsScene* RowsSceneOf(const Draws::SceneBuffers& a_scene) { return Extensions::SceneResourcesOf<WaterRowsScene>(a_scene, rowsScene); }

		/** @brief Uploads the adopted rows once per change of their contents. */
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

		void SelectFrame(Api::FrameBindingSelect& a_select)
		{
			if (const auto* scene = RowsSceneOf(a_select.scene); scene && scene->frame)
				a_select.buffer = &scene->frame;
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		rowFamily = a_context.RegisterTableFamily({ .name = "water rows", .make = &MakeRows, .assign = &AssignRows, .clear = &ClearRows, .recycle = &RecycleRow, .recordWord = kWaterRecordWord, .rows = &RowCount });
		component = a_context.RegisterCoordinatorComponent({ .name = "water-rows", .make = &MakeRowsComponent, .residency = { .resident = &ListWater, .left = &UnlistWater } });
		rowsScene = a_context.RegisterSceneResources(
			{ .name = "water-rows", .setup = &SetupRowsScene });
		a_context.RegisterCommitHook({ .name = "water-rows", .commit = &CommitRows });
		a_context.RegisterFrameBinding({ .name = "water object rows SRV", .textureRegister = Indirect::kObjectRowsRegister, .select = &SelectRows });
		a_context.RegisterFrameBinding({ .name = "water frame row SRV", .textureRegister = kFrameRowRegister, .select = &SelectFrame });
	}
}
