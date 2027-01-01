#pragma once

// The CPU culls' form of the shader's frustum words.

#include "SceneRenderer/Scene/Model/Records.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace SceneRenderer::Direct
{
	/**
	 * @brief Per object slot, the frame it was last in the main camera's frustum. Any thread. Chunks are made on first write and never moved or
	 * freed while DCLF runs.
	 */
	class StampTable
	{
	public:
		static constexpr std::uint32_t kChunkShift = 16;
		static constexpr std::uint32_t kChunk = 1u << kChunkShift;
		static constexpr std::uint32_t kChunks = (kObjectIndexMask + 1) >> kChunkShift;

		~StampTable()
		{
			for (auto& chunk : chunks)
				delete[] chunk.load(std::memory_order_acquire);
		}
		std::uint32_t Load(std::uint32_t a_object) const
		{
			const auto* chunk = chunks[(a_object & kObjectIndexMask) >> kChunkShift].load(std::memory_order_acquire);
			return chunk ? chunk[a_object & (kChunk - 1)].load(std::memory_order_relaxed) : 0u;
		}
		void Store(std::uint32_t a_object, std::uint32_t a_word)
		{
			Chunk(a_object)[a_object & (kChunk - 1)].store(a_word, std::memory_order_relaxed);
		}

	private:
		std::atomic<std::uint32_t>* Chunk(std::uint32_t a_object)
		{
			auto& slot = chunks[(a_object & kObjectIndexMask) >> kChunkShift];
			if (auto* chunk = slot.load(std::memory_order_acquire))
				return chunk;
			auto* made = new std::atomic<std::uint32_t>[kChunk]();
			std::atomic<std::uint32_t>* expected = nullptr;
			if (slot.compare_exchange_strong(expected, made, std::memory_order_acq_rel, std::memory_order_acquire))
				return made;
			delete[] made;
			return expected;
		}
		std::array<std::atomic<std::atomic<std::uint32_t>*>, kChunks> chunks{};
	};
	inline StampTable frustumStamps;
}
