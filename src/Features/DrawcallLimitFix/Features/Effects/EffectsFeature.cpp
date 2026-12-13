// The Effects feature's entry. Registers its object classes, the Effect port, write hooks and diagnostics.

#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectDescriptors.h"

namespace DCLF::Features::Effects
{
	namespace
	{
		void Install(Api::InstallContext& a_context)
		{
			// Blended effects draw in the forward epoch. Opaque effects and decals draw in the G-buffer.
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::Effect });
			a_context.RegisterObjectClass({ .objectClass = Api::ObjectClass::OpaqueEffect });
			// Needed by name, because the integrations install after the features.
			NeedLightLimitFix(a_context);
			// Must register after the object class.
			RegisterPort(a_context);
			RegisterPrograms(a_context);
			RegisterFrame(a_context);
			RegisterReport(a_context);
			// Must install after Core's Lighting write hooks.
			InstallWrites();
		}
	}

	Api::Feature Feature()
	{
		return { "effects", &Install };
	}
}
