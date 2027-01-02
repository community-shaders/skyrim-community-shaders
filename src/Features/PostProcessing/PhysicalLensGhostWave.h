#pragma once
#include <array>

namespace PhysicalLensGhostWave
{
	inline constexpr unsigned Size = 512;
	struct Parameters
	{
		std::array<float, 4> aperture{}, surface{};
	};
}
