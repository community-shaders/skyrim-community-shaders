// Advanced Skin's wetness field. Its material table is in SkinMaterials.cpp.

#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/ActorValues.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "Utils/Zones.h"

#include "Features/Skin.h"

#include <cstdint>

namespace DCLF::Integrations::AdvancedSkin
{
	namespace
	{
		ActorValues& Actors()
		{
			static ActorValues actors;
			return actors;
		}

		void Membership(const Api::ShadingFieldMembership& a_membership)
		{
			auto& actors = Actors();
			for (const auto& change : a_membership.changes) {
				if (change.clear)
					actors.Clear();
				else
					actors.Set(change.slot, change.owner);
			}
		}

		void Capture(Api::ShadingFieldCapture& a_capture)
		{
			DCLF_ZONE("CS.DCLF.Capture.Wetness");
			const auto& skin = globals::features::skin;
			const auto wetness = skin.loaded && skin.settings.EnableSkin ? Skin::HeldWetness() : nullptr;
			Actors().Update([&](const void* a_actor) {
				const auto value = wetness ? wetness->Of(a_actor) : float4{};
				return ActorValues::Value{ value.x, value.y, value.z, value.w }; }, [&](std::uint32_t a_slot, const ActorValues::Value& a_value) { a_capture.Put(a_slot, a_value); });
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterShadingField({ .name = "wetness", .field = Api::ShadingRowField::SkinPerGeometry, .members = Api::EntryClass::ActorOwned, .membership = &Membership, .capture = &Capture });
			InstallMaterials(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "advanced skin", .install = &Install, .status = [] { return FeatureStatus(globals::features::skin); } };
	}
}
