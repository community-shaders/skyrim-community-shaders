#include "RefusedNames.h"

#include "Utils/Hash.h"

namespace SceneRenderer
{
	RefusedNames::Claim RefusedNames::Take(Ineligible a_reason, bool a_hidden, std::string_view a_name, std::string_view a_parent)
	{
		const auto reason = static_cast<std::size_t>(a_reason);
		if (reason >= kReasons || names[a_hidden][reason] >= kNamesPerReason)
			return Claim::Skipped;
		Util::Fnv1a key;
		key.Mix(static_cast<std::uint64_t>(reason) * 2 + a_hidden);
		key.Mix(std::hash<std::string_view>{}(a_name));
		key.Mix(std::hash<std::string_view>{}(a_parent));
		if (!named.insert(key.value).second)
			return Claim::Skipped;
		return ++names[a_hidden][reason] == kNamesPerReason ? Claim::Last : Claim::Named;
	}

	bool RefusedNames::Full(Ineligible a_reason) const
	{
		const auto reason = static_cast<std::size_t>(a_reason);
		return reason >= kReasons || (names[0][reason] >= kNamesPerReason && names[1][reason] >= kNamesPerReason);
	}
}
