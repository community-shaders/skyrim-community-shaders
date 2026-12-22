// TruePBR's hybrid material objects: a non-PBR mesh whose projected material has a PBR configuration. TruePBR marks the mesh's
// geometry with the configuration's index when it clones the model. The join reads the mark, the object's projected colour row
// carries the index, and the values are a table every colour draw can read at t28.

#include "Features/DrawcallLimitFix/Integrations/TruePBR/TruePBRIntegration.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "TruePBR.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>

namespace DCLF::Integrations::TruePBR
{
	namespace
	{
		using Row = ::TruePBR::HybridMaterial;
		using Table = ::TruePBR::HybridMaterials;

		// Set at install, before any join.
		Api::GeometryExtraId materialObjectExtra;
		Api::FrameRowSetId materialObjects;

		// The producers run one at a time in frame order.
		KeptWholeArray<Row> producedRows;

		// The table never shrinks, and has a row even without a configuration, so t28 always names a buffer.
		std::uint32_t RowCount(const Table* a_table) { return a_table ? (std::max)(static_cast<std::uint32_t>(a_table->size()), 1u) : 1u; }

		Api::FrameValueInput Kick(const Api::FrameRowSetKick&) { return { globals::features::truePBR.hybridMaterials.load() }; }

		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(producedRows);
			const auto* table = a_producer.Input<Table>();
			auto& rows = producedRows.Mutable();
			const auto count = RowCount(table);
			if (rows.size() < count) {
				const std::size_t first = rows.size();
				rows.resize(count, Row{});
				producedRows.MarkRange(first, count - first);
			}
			// Each menu edit publishes a new table.
			if (!table)
				return;
			for (std::size_t i = 0; i < table->size(); ++i) {
				if (std::memcmp(&rows[i], &(*table)[i], sizeof(Row)) == 0)
					continue;
				rows[i] = (*table)[i];
				producedRows.Mark(i);
			}
		}

		void Send(Api::FrameRowSetProducer& a_producer) { a_producer.Send(producedRows); }

		void Select(Api::FrameBindingSelect& a_select)
		{
			if (a_select.renderThread)
				a_select.index = FrameValues::Get().RowSetIndex(materialObjects);
		}

		// Lighting.hlsl reads it only in a hybrid pass, whose objects have an index.
		float ProjectedValue(const Api::LightingJoinView& a_view) { return static_cast<float>((std::max)(MaterialObjectOf(a_view), std::int64_t{ 0 })); }
	}

	std::int64_t MaterialObjectOf(const Api::LightingJoinView& a_view)
	{
		// Both of the record's missing and wrong type values are negative.
		return a_view.Extra(materialObjectExtra);
	}

	void InstallMaterialObjects(Api::InstallContext& a_context)
	{
		materialObjectExtra = a_context.DeclareGeometryExtra(::TruePBR::kMaterialObjectKey);
		a_context.RegisterProjectedValue(&ProjectedValue);
		materialObjects = a_context.RegisterFrameRowSet({ .name = "pbr-material-objects",
			.stride = sizeof(Row),
			.kick = &Kick,
			.sample = &Sample,
			.send = &Send,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; },
			.postRows = [] { return RowCount(globals::features::truePBR.hybridMaterials.load().get()); } });
		a_context.RegisterFrameBinding({ .name = "pbr material objects SRV", .textureRegister = kMaterialObjectsRegister, .select = &Select });
	}
}
