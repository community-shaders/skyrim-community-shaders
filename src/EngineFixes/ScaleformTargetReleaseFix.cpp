#include "ScaleformTargetReleaseFix.h"

#include "Utils/VersionedRelocation.h"

namespace
{
	// After the texture getter returns: keep the texture in rsi, InitTexture (GTexture vtable +0x60) with it, then the texture's
	// Release (vtable +0x10).
	constexpr auto WrapThenRelease = REL::make_pattern<
		"48 8B F0 "
		"4C 8B 0B 45 33 C0 48 8B D0 48 8B CB 41 FF 51 60 "
		"48 8B 16 48 8B CE FF 52 10">();
	constexpr std::uintptr_t WrapThenReleaseAt = 0x182;  // just after the getter's call
	constexpr std::uintptr_t ReleaseAt = 0x19b;          // call qword ptr [rdx + 0x10]
}

void ScaleformTargetReleaseFix::Install()
{
	if (!Util::VersionedRelocation::IsAtLeastAE1799())
		return;  // 1.6 and SE take no reference and release none

	const auto addTexture = REL::ID(84469).address();
	if (!REL::verify_code(addTexture + WrapThenReleaseAt, WrapThenRelease)) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code in BSScaleformImageLoader::AddTexture (another mod or an unverified runtime)", GetName());
		return;
	}
	constexpr std::uint8_t nop3[] = { 0x0F, 0x1F, 0x00 };
	REL::safe_write(addTexture + ReleaseAt, nop3, sizeof(nop3));
}
