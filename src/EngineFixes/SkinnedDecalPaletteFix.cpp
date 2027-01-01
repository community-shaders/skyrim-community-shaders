#include "SkinnedDecalPaletteFix.h"

EngineFix::Result SkinnedDecalPaletteFix::Install()
{
	stl::write_vfunc<0x25, BSTempEffectGeometryDecal_Initialize>(RE::VTABLE_BSTempEffectGeometryDecal[0]);
	return Result::Applied;
}

void SkinnedDecalPaletteFix::BSTempEffectGeometryDecal_Initialize::thunk(RE::BSTempEffectGeometryDecal* a_this)
{
	// A queued decal is made by a later call on another thread, from the matrices this first call filled.
	if (!a_this->queuedDecal)
		if (auto* const geometry = a_this->attachedGeometry.get())
			if (auto* const skin = geometry->GetGeometryRuntimeData().skinInstance.get()) {
				// The engine's own update: under the skin's lock, and once per engine frame.
				using UpdateSkinInstance = void (*)(RE::NiSkinInstance*, const RE::NiTransform*);
				static const REL::Relocation<UpdateSkinInstance> updateSkinInstance{ REL::RelocationID(75655, 77461) };
				updateSkinInstance(skin, &geometry->world);
			}
	func(a_this);
}
