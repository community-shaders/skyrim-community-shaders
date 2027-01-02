#pragma once

#include <DirectXTex.h>

#include <memory>
#include <optional>

namespace Screenshot
{
	/** @brief How a frame is encoded with HDR on: gamma 2.2 scene values times the paper white, as PQ in BT.2020 (HDROutputCS.hlsl). */
	struct HdrEncoding
	{
		float paperWhite = 203.0f;
		float peakNits = 1000.0f;
	};

	/**
	 * @brief A frame as opaque R8G8B8A8_UNORM pixels. With a_hdr, what is darker than about the paper white keeps its look, and the highlights are
	 * compressed below white. Null when the format can't be read or memory is short.
	 */
	std::shared_ptr<const DirectX::ScratchImage> MakeSdrPicture(const DirectX::Image& a_frame, std::optional<HdrEncoding> a_hdr);
}
