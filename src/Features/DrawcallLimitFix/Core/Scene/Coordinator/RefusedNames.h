#pragma once

// The log's names of the objects DCLF refuses for good. Nothing else draws them, so each is a gap in the picture unless nothing of it
// would show. Scene lane only, except the texture test, which runs on the streaming lane.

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
		enum class Look : std::uint8_t
		{
			Shows,
			Blank,   // every texel is transparent, so nothing of it would show
			Unread,  // its texture is being read
		};

		/**
		 * @brief Whether anything of a_leaf shows, from its alpha, its material and its diffuse texture's file. An unused overlay slot is a
		 * whole shape with a clear texture. A texture with no readable file, as one made at run time, counts as showing.
		 */
		static Look LookOf(const SceneCapture::LeafView& a_leaf);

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

		/** @brief A refused object that shows nothing now. Its texture or material can change, so it is looked at again. */
		struct Waiting
		{
			Ineligible reason = Ineligible::None;
			bool shadowOnly = false;
		};
		/** @brief The waiting objects by geometry, as keys that are never read. */
		ankerl::unordered_dense::map<const void*, Waiting> waiting;
		static constexpr std::size_t kMaxWaiting = 256;
		static constexpr std::uint32_t kWalksPerLook = 64;

	private:
		static constexpr std::size_t kReasons = static_cast<std::size_t>(Ineligible::Count);
		std::array<std::array<std::uint32_t, kReasons>, 2> names{};  // by hidden, then reason
		ankerl::unordered_dense::set<std::uint64_t> named;
	};
}
