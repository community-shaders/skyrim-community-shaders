#pragma once

// A word of texture streaming's feedback (TextureFeedback.h), as Common/DCLFTextureFeedback.hlsli writes it: the epoch in the high 16 bits
// and the value in the low 16.

#include <cstdint>

namespace DCLF::TextureFeedback
{
	// An epoch is 64 frames, the period of the shaders' pixel pattern, so each epoch's finest value covers every pixel once.
	// Epochs run from 1 to 0xFFFF, so a zero word is empty.
	inline constexpr std::uint32_t kEpochShift = 16, kValueMask = 0xFFFFu, kEpochFrameShift = 6, kLastEpoch = 0xFFFFu;

	// Values store the footprint, log2 of the UV one pixel covers.
	inline constexpr float kFootprintOffset = 32.0f, kFootprintScale = 256.0f;

	// The epochs each new user of a slot starts further on. Accepts takes the epoch before the copy's and the one after, so three would
	// keep a past user's words out. The fourth covers a read so slow that the copy under it is already two epochs newer.
	inline constexpr std::uint32_t kTenancyEpochs = 4;

	/**
	 * @brief What a slot's user adds to its epochs, below kLastEpoch. a_generation counts the slot's users before it.
	 * Time and reuse both move the epochs on, so they never cancel, and a past user's word is always too old.
	 */
	constexpr std::uint32_t TenancyOf(std::uint32_t a_generation) { return (a_generation % kLastEpoch) * kTenancyEpochs % kLastEpoch; }

	/** @brief The epoch that a slot's user writes in a frame of SharedData::FrameCountAlwaysActive. */
	constexpr std::uint32_t EpochOf(std::uint32_t a_frame, std::uint32_t a_tenancy) { return ((a_frame >> kEpochFrameShift) + a_tenancy) % kLastEpoch + 1; }

	/**
	 * @brief Whether a word in the copy of a_frame is the slot's user's, and was drawn in the 64 to 128 frames before the copy.
	 * A later copy that tore the read gives words of the next epoch, which count too.
	 */
	constexpr bool Accepts(std::uint32_t a_word, std::uint32_t a_frame, std::uint32_t a_tenancy)
	{
		const std::uint32_t epoch = a_word >> kEpochShift;
		if (!epoch)
			return false;
		// How far the word is behind, from one epoch ahead.
		return (EpochOf(a_frame, a_tenancy) + 1 + kLastEpoch - epoch) % kLastEpoch <= 2;
	}

	constexpr float FootprintOf(std::uint32_t a_word) { return static_cast<float>(a_word & kValueMask) / kFootprintScale - kFootprintOffset; }
}
