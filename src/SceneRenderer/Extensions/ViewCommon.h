#pragma once

// The phases and view bits of every feature view of both families, resolved once at install.

#include "SceneRenderer/Api/ViewCommon.h"

#include <array>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	struct ViewBitTable
	{
		std::uint8_t phases = 0;     // both families
		std::uint32_t viewBits = 0;  // both families
		// The view bits each set phase bit takes part in, including Core's main and caster phases.
		std::array<std::uint32_t, 8> viewBitsOfPhaseBit{};
		std::array<std::uint32_t, 256> viewBitsOfPhases{};
	};

	namespace Detail
	{
		inline ViewBitTable resolvedViewBits;
	}

	inline const ViewBitTable& ResolvedViewBits() { return Detail::resolvedViewBits; }

	// After ResolveViews and ResolveShadowViews. A phase or view bit that is empty, has several bits, or clashes with Core's or another
	// view's is fatal.
	void ResolveViewBits();
}
