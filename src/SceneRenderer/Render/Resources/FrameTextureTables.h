#pragma once
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"

#include <OpenRenderGraph/Runtime.h>
#include <Render/RunRef.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

// D3D12's descriptor tables of the frame record's textures, bound by the main layouts (DrawLayout.h, kFramePushTextures).

namespace org::runtime
{
	class IDescriptorService;
}

namespace SceneRenderer::Draws
{
	/**
	 * @brief A slot per texture register, so a stage samples a frame texture without loading its heap index from the record for every pixel.
	 *
	 * A recorded list names its table's first slot and is submitted again in later frames with other textures, so a table belongs to a run's
	 * lease index. The run's commit writes it before the submission. ORG gives a lease to a new run only once the GPU is done with the last
	 * one, so a table never changes while it is read. Recordings that are not submitted again take a table of their own (Hold).
	 *
	 * The render thread takes no lock here. Tables come in ranges of kRangeLeases, made once a lease of the range is first used, normally
	 * by the recording thread.
	 */
	class FrameTextureTables
	{
	public:
		/** @brief kTextureRegisters slots that never change while held. */
		class Held
		{
		public:
			virtual ~Held() = default;
			std::uint32_t first = 0;
		};

		/** @brief Null, logged, without a descriptor service. */
		static std::shared_ptr<FrameTextureTables> Create(rhi::Device a_device);

		FrameTextureTables(rhi::Device a_device, std::shared_ptr<org::runtime::IDescriptorService> a_service);
		~FrameTextureTables();
		FrameTextureTables(const FrameTextureTables&) = delete;
		FrameTextureTables& operator=(const FrameTextureTables&) = delete;

		/** @brief Any thread, without a lock. The first slot of the run's table. */
		std::uint32_t First(const org::RunRef& a_run);

		/** @brief Render thread, inside the run's commit. Writes the textures of the record the run's draws read. */
		void Write(const org::RunRef& a_run, std::span<const std::uint32_t, kTextureRegisters> a_textures);

		/** @brief Render thread, inside the run's commit. For a run that draws with the last written record. */
		void Carry(const org::RunRef& a_run);

		/** @brief Render thread, after a Write. A table of the last written textures, to keep until the GPU is done with it. */
		std::shared_ptr<const Held> Hold();

	private:
		struct Pool;
		// A lease index at or past kMaxSlots is fatal here. ORG never gives one out.
		static constexpr std::uint32_t kRangeLeases = 64;
		static constexpr std::uint32_t kRanges = org::Runtime::kMaxSlots / kRangeLeases;

		void Copy(const rhi::DescriptorSlot& a_first);
		rhi::DescriptorSlot TableOf(const org::RunRef& a_run);
		std::uint32_t MakeRange(std::uint32_t a_range);

		rhi::Device device;
		std::shared_ptr<org::runtime::IDescriptorService> service;
		rhi::DescriptorHeapHandle heap{};  // set with the first range
		// Each range's first slot, published once and never changed.
		static constexpr std::uint32_t kNoRange = ~0u;
		std::array<std::atomic<std::uint32_t>, kRanges> ranges;
		// Render thread.
		std::shared_ptr<Pool> pool;
		std::array<std::uint32_t, kTextureRegisters> current{};
		bool written = false;
		std::shared_ptr<const Held> held;  // current's table, once asked for
	};
}
