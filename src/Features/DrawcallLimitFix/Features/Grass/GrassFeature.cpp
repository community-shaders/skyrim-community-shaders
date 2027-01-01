#include "Features/DrawcallLimitFix/Features/Grass/Grass.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Grass
{
	namespace
	{
		bool ClaimsGeometry(const Api::GeometryClaimFacts& a_facts)
		{
			static const REL::Relocation<const RE::NiRTTI*> grassRtti{ RE::BSGrassShaderProperty::Ni_RTTI };
			return a_facts.propertyRtti == grassRtti.get();
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterGeometryClaim({ .family = "grass", .claims = &ClaimsGeometry });
			RegisterTables(a_context);
			RegisterPasses(a_context);
			RegisterFamily(a_context);
			RegisterReport(a_context);
		}
	}

	Api::Feature Feature()
	{
		// Registered before any grass loads.
		return { .name = "grass", .install = &Install, .earlyHooks = &InstallHooks, .preflight = &PreflightHooks };
	}
}
