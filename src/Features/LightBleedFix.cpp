#include "LightBleedFix.h"

#include "I18n/I18n.h"

#define I18N_KEY_PREFIX "feature.light_bleed_fix."

void LightBleedFix::PostPostLoad()
{
	// Every SKSE plugin has loaded by now and the shader disk cache has not been validated yet.
	if (GetModuleHandleW(L"LightBleedFix.dll") != nullptr) {
		logger::info("[Light Bleed Fix] Light Bleed Fix plugin detected, compatibility enabled");
		return;
	}
	if (loaded) {
		loaded = false;
		failedLoadedMessage = T(TKEY("companion_missing"), "LightBleedFix.dll was not detected. Install and enable the Light Bleed Fix SKSE plugin, then restart the game.");
	}
	logger::info("[Light Bleed Fix] Light Bleed Fix plugin not detected, compatibility disabled");
}

#undef I18N_KEY_PREFIX
