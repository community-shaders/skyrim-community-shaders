#pragma once

#include <cstring>

namespace Snapshot
{
	/** @brief CommonLib's type has no comparison, so a block that holds it could not default its own. */
	struct ImageSpaceValues : RE::ImageSpaceData
	{
		ImageSpaceValues& operator=(const RE::ImageSpaceData& a_data)
		{
			static_cast<RE::ImageSpaceData&>(*this) = a_data;
			return *this;
		}

		// The bytes, so a NaN equals itself and does not publish a new block each update.
		bool operator==(const ImageSpaceValues& a_other) const { return std::memcmp(this, &a_other, sizeof(*this)) == 0; }
	};
	static_assert(sizeof(ImageSpaceValues) == sizeof(RE::ImageSpaceData));
}
