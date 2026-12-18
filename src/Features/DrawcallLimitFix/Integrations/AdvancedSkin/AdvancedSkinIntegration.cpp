// Advanced Skin's wetness field: its membership hook and its capture with the frame values' inputs (native's game half). Its material table is in SkinMaterials.cpp.

#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "Utils/Zones.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/OwnerValues.h"

#include "Features/Skin.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::AdvancedSkin
{
	namespace
	{
		// The capture's actor index. Membership comes from the coordinator's walks through the log. Values and fan-out are the render thread's.
		OwnerValues& Owners()
		{
			static OwnerValues owners;
			return owners;
		}

		// The last capture's counts, for the diagnostic capture.
		OwnerValues::Stats lastStats;

		void Membership(const Api::ShadingFieldMembership& a_membership)
		{
			auto& owners = Owners();
			for (const auto& change : a_membership.changes) {
				if (change.clear)
					owners.Clear();
				else
					owners.Set(change.slot, change.group, change.identity, change.resetValue);
			}
		}

		void Capture(Api::ShadingFieldCapture& a_capture)
		{
			// Skin::GetWetness reads the adopted snapshot's wetness block: the game side took every loaded actor's wetness and
			// stepped its fades once per update.
			DCLF_ZONE("CS.DCLF.Capture.Wetness");
			auto& skin = globals::features::skin;
			const bool wetness = skin.loaded && skin.settings.EnableSkin;
			// Use the render thread's own membership index and the newest publication's geometries, never the coordinator's tables.
			const auto geometry = a_capture.objectGeometry;
			const auto wetnessStats = Owners().Update([&](std::uint32_t o) {
				auto* mesh = o < geometry.size() ? geometry[o] : nullptr;
				const float4 value = wetness && mesh ? skin.GetWetness(mesh) : float4{};
				return OwnerValues::Value{ value.x, value.y, value.z, value.w };
			}, [&](std::uint32_t o, const auto& row) { a_capture.Put(o, row); });
			lastStats = wetnessStats;
			TracyPlot("CS.DCLF.Wetness.Actors", static_cast<std::int64_t>(wetnessStats.actors));
			TracyPlot("CS.DCLF.Wetness.ChangedActors", static_cast<std::int64_t>(wetnessStats.changed));
			TracyPlot("CS.DCLF.Wetness.VisitedMeshes", static_cast<std::int64_t>(wetnessStats.visited));
		}

		void Install(Api::InstallContext& a_context)
		{
			// Features/Actors' class, registered published whatever its toggle.
			a_context.RegisterShadingField({ .name = "wetness", .field = Api::ShadingRowField::SkinPerGeometry, .members = Api::EntryClass::ActorOwned,
				.membership = &Membership, .capture = &Capture });
			InstallMaterials(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "advanced skin", .install = &Install, .status = [] { return FeatureStatus(globals::features::skin); } };
	}

	std::vector<std::string> GrowthLines()
	{
		const auto& owners = Owners();
		std::vector<std::string> lines{ fmt::format("advanced skin wetness groups {}", owners.GroupCount()),
			fmt::format("advanced skin wetness slots {}", owners.SlotCount()),
			fmt::format("advanced skin wetness last capture actors {}, changed {}, visited {}, members {}", lastStats.actors, lastStats.changed, lastStats.visited,
				lastStats.members) };
		for (auto& line : MaterialGrowthLines())
			lines.push_back(std::move(line));
		return lines;
	}
}
