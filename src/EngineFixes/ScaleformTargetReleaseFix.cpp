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
	// 1.6.1170 and SE take no reference and release none. The GOG build (1.6.1179) has 1.7.99's AddTexture, so it needs the fix too.
	if (!Util::VersionedRelocation::IsAtLeastAE1799() && !Util::Runtime::IsGog())
		return;

	const auto addTexture = REL::ID(84469).address();
	if (!REL::verify_code(addTexture + WrapThenReleaseAt, WrapThenRelease)) {
		logger::warn("[Engine Fixes] {} not applied: unexpected code in BSScaleformImageLoader::AddTexture (another mod or an unverified runtime)", GetName());
		return;
	}
	constexpr std::uint8_t nop3[] = { 0x0F, 0x1F, 0x00 };
	REL::safe_write(addTexture + ReleaseAt, nop3, sizeof(nop3));
}
