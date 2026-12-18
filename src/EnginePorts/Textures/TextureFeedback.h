#pragma once

#include "RenderGraph/BufferRef.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct ID3D11ShaderResourceView;

namespace org
{
	class RenderPass;
}

// Texture streaming's feedback. One word per material slot, then one per grass bucket, in video memory, which the colour pass's pixel stages write.
// The colour epoch copies the words into a readback region of its run, and the streaming worker reads the newest done copy.
// Nothing waits, and the CPU never writes the buffer. A word carries the epoch it was written in, so each word of any copy is
// valid on its own: a copy torn by a later one, or an older one, only gives older words.
namespace DCLF::TextureFeedback
{
	// A slot's word is at the slot. Slots are 16 bits.
	inline constexpr std::uint32_t kSlots = 1u << 16;
	// A grass bucket's word is at kSlots plus the bucket's slot (RunGrass.hlsl).
	inline constexpr std::uint32_t kGrassSlots = 1024, kWords = kSlots + kGrassSlots;

	/** @brief The textures of each live grass bucket, by slot: identities, never dereferenced. Null for an empty place. */
	using GrassViews = std::vector<std::array<const ID3D11ShaderResourceView*, 6>>;
	/** @brief Any thread. What the streaming worker asks resolution for, until the next call. */
	void PublishGrassViews(std::shared_ptr<const GrassViews> a_views);
	/** @brief Any thread. Null before the first grass. */
	std::shared_ptr<const GrassViews> PublishedGrassViews();

	// A word is the epoch in the high 16 bits and the value in the low 16. Epochs run from 1 to 0xFFFF, so a zero word is empty.
	// An epoch is 64 frames, the period of Lighting.hlsl's pixel pattern, so each epoch's finest value covers every pixel once.
	inline constexpr std::uint32_t kEpochShift = 16, kValueMask = 0xFFFFu, kEpochFrameShift = 6, kLastEpoch = 0xFFFFu;

	/** @brief The epoch of a frame of SharedData::FrameCountAlwaysActive, as Lighting.hlsl computes it. */
	constexpr std::uint32_t EpochOf(std::uint32_t a_frame) { return (a_frame >> kEpochFrameShift) % kLastEpoch + 1; }

	// Values store the footprint, log2 of the UV one pixel covers, as Lighting.hlsl encodes it.
	inline constexpr float kFootprintOffset = 32.0f, kFootprintScale = 256.0f;

	/** @brief Any thread. Makes the buffer and its readback once, when the graph's host is up. */
	void Ensure();

	/** @brief Any thread. The view ref the pixel stages write through, or null. */
	RenderGraph::BufferRef Ref();

	/** @brief A graph build. The colour epoch's copy of the words into the run's readback region, or null without the buffer. */
	std::shared_ptr<org::RenderPass> MakeReadbackPass();

	/** @brief Render thread, in the colour commit: the run's region holds its last execution's copy, which is done. */
	void NoteColourCommit();

	/**
	 * @brief The streaming worker. Calls a_read with the newest done copy's kWords words, mapped only during the call, and the frame
	 * it was recorded in, if no earlier call read that copy. Returns whether it did.
	 */
	bool ReadNewest(const std::function<void(const std::uint32_t*, std::uint32_t)>& a_read);

	/** @brief The readback's counts since the last take: copies read, and their age in frames when read (sum and largest). */
	struct ReadbackStats
	{
		std::uint64_t reads = 0, ageFrames = 0;
		std::uint32_t maxAge = 0;
	};
	ReadbackStats TakeReadbackStats();
}
