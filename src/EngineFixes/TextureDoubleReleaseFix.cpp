#include "TextureDoubleReleaseFix.h"

#include "Utils/VersionedRelocation.h"

namespace
{
	constexpr std::uintptr_t FirstReleasesOffset = 0x21;
	// The older releases (view, resource, UAV), the destructor's (resource, UAV, view), then the size of the freed texture.
	constexpr auto BothReleases = REL::make_pattern<
		"48 8B 4A 10 48 85 C9 74 06 48 8B 01 FF 50 10 "
		"48 8B 0B 48 85 C9 74 06 48 8B 01 FF 50 10 "
		"48 8B 4B 08 48 85 C9 74 07 48 8B 01 FF 50 10 90 "
		"48 8B 0B 48 85 C9 74 06 48 8B 01 FF 50 10 "
		"48 8B 4B 08 48 85 C9 74 06 48 8B 01 FF 50 10 "
		"48 8B 4B 10 48 85 C9 74 07 48 8B 01 FF 50 10 90 "
		"BA 28 00 00 00">();
	constexpr std::uint8_t JumpToDestructor[]{ 0xEB, 0x2B };
}

void TextureDoubleReleaseFix::Install()
{
	if (!Util::VersionedRelocation::IsAtLeastAE1799())
		return;

	const auto firstReleases = REL::ID(77322).address() + FirstReleasesOffset;
	if (!REL::safe_write(firstReleases, JumpToDestructor, sizeof(JumpToDestructor), BothReleases))
		logger::warn("[Engine Fixes] {} not applied: unexpected code at the texture release (another mod or an unverified runtime)", GetName());
}
