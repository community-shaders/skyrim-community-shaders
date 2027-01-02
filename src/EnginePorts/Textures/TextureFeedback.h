#pragma once

#include "EnginePorts/Textures/TextureFeedbackWord.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"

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

// Texture streaming's feedback. One word per material slot, then one per grass draw slot, in video memory, which the colour pass's pixel
// stages write. The colour epoch copies the words into a readback region of its run, and the streaming worker reads the newest done copy.
// Nothing waits. A word carries the epoch it was written in, so each is valid on its own: a torn or older copy only gives older words.
// A slot passes from one material or bucket to the next, and the word of the one before may still be there. Each user of a slot counts its
// epochs from a start of its own (TenancyOf), which its row gives the shaders, so the worker tells its words from a past user's.
namespace DCLF::TextureFeedback
{
	// A slot's word is at the slot. Slots are 16 bits.
	inline constexpr std::uint32_t kSlots = 1u << 16;
	// A grass draw slot is a bucket's tier, whose word is at kSlots plus the slot (RunGrass.hlsl): each tier can have textures of its own.
	inline constexpr std::uint32_t kGrassSlots = 3072, kWords = kSlots + kGrassSlots;

	struct GrassSlot
	{
		std::array<const ID3D11ShaderResourceView*, 7> views{};  // identities, never dereferenced. Null for an empty place, all null without a mesh
		std::uint32_t tenancy = 0;                               // as in the bucket's row
	};
	/** @brief By grass draw slot. */
	using GrassViews = std::vector<GrassSlot>;
	/** @brief Any thread. What the streaming worker asks resolution for, until the next call. */
	void PublishGrassViews(std::shared_ptr<const GrassViews> a_views);
	/** @brief Any thread. Null before the first grass. */
	std::shared_ptr<const GrassViews> PublishedGrassViews();

	/** @brief Any thread. Makes the buffer and its readback once, when the graph's host is up. */
	void Ensure();

	/** @brief Any thread. What the pixel stages write through, or null. */
	RenderGraph::BufferRef Ref();

	/** @brief A graph build. The colour epoch's copy into the run's readback region, or null without the buffer. */
	std::shared_ptr<org::RenderPass> MakeReadbackPass();

	/** @brief Render thread, in the colour commit: the run's region holds its last execution's copy, which is done. */
	void NoteColourCommit();

	/**
	 * @brief The streaming worker. Calls a_read with the newest done copy's kWords words, mapped only during the call, and its frame.
	 * False when an earlier call read that copy.
	 */
	bool ReadNewest(const std::function<void(const std::uint32_t*, std::uint32_t)>& a_read);
}
