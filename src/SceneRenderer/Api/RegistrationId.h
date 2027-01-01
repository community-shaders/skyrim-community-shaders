#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	/** @brief A registration's place in its list. Each Tag makes a type of its own, so one list's id is never taken for another's. */
	template <class Tag>
	struct RegistrationId
	{
		std::uint32_t index = ~0u;
		explicit operator bool() const { return index != ~0u; }
		bool operator==(const RegistrationId&) const = default;
	};
}
