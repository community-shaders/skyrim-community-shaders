#pragma once

// The log's names of the objects DCLF refuses for good. Nothing else draws them, so each is a gap in the picture. Scene lane only.

#include <array>
#include <cstdint>
#include <string_view>

#include <ankerl/unordered_dense.h>

#include "Features/DrawcallLimitFix/Core/Scene/Model/Eligibility.h"

namespace DCLF
{
	class RefusedNames
	{
	public:
		/** @brief Each reason's names, for objects in sight and for hidden ones. */
		static constexpr std::uint32_t kNamesPerReason = 16;
		enum class Claim : std::uint8_t
		{
			Named,   // the caller logs it
			Last,    // the same, and later ones of the reason are not named
			Skipped  // named before, or past the last name
		};
		/** @brief Copies of a model come with the same names, and one line stands for all of them. */
		Claim Take(Ineligible a_reason, bool a_hidden, std::string_view a_name, std::string_view a_parent);
		/** @brief Whether no object of a_reason is named any more. */
		bool Full(Ineligible a_reason) const;

	private:
		static constexpr std::size_t kReasons = static_cast<std::size_t>(Ineligible::Count);
		std::array<std::array<std::uint32_t, kReasons>, 2> names{};  // by hidden, then reason
		ankerl::unordered_dense::set<std::uint64_t> named;
	};
}
