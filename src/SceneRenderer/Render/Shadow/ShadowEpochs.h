#pragma once

// Helpers shared by the shadow epoch files.

// ShadowPayload.h is not self-contained: Internal.h includes it in its fixed order, after the types it uses.
#include "Features/DrawcallLimitFix/Core/Render/Internal.h"

#include <cstdint>

namespace DCLF::Draws
{
	std::uint32_t EngineRasterStateId(std::uint32_t a_fill, std::uint32_t a_cull, std::uint32_t a_bias, std::uint32_t a_scissor, std::uint32_t a_renderMode);

	ShadowViewLayout LayoutOf(const PendingView& a_view, std::uint32_t a_slot, std::uint32_t a_mode, std::uint32_t a_target);
}
