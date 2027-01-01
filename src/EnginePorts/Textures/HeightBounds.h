#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/BufferRef.h"

struct ID3D11ShaderResourceView;

namespace DCLF
{
	/**
	 * @brief What Extended Materials' mesh parallax traces through: a pyramid of (min, max) cells per height texture
	 * (ExtendedMaterialsHeightPyramidLayout.hlsli), from the finest mip loaded in one import of it.
	 *
	 * The scene lane asks and owns the storage. The render owner builds a few textures a frame and answers once that run was submitted.
	 * Nothing waits: until then, and for a texture without a pyramid, a draw has a null ref, which the shaders read as the full range.
	 */
	class HeightBounds
	{
	public:
		struct Chunk;

		class Pyramid;
		/** @brief Pyramids that were built, or whose texture went before that. An identity: the asker knows whether it still holds it. */
		using Replies = RenderGraph::Frame::EventQueue<const Pyramid*, 1024>;

		/** @brief Its place in the storage is free again when the last holder goes, so whoever hands out its ref holds it. */
		class Pyramid
		{
		public:
			~Pyramid();
			Pyramid(const Pyramid&) = delete;
			Pyramid& operator=(const Pyramid&) = delete;

			/** @brief The run that built it was submitted, so every draw recorded into a later frame may read it. Any thread. */
			bool Built() const { return built.load(std::memory_order_acquire); }
			RenderGraph::BufferRef Ref() const { return ref; }
			/** @brief a_view is only compared. */
			bool Of(const ID3D11ShaderResourceView* a_view, std::uint32_t a_channel) const { return view == a_view && channel == a_channel; }

		private:
			friend class HeightBounds;
			Pyramid() = default;

			std::shared_ptr<Chunk> chunk;
			std::uint32_t place = 0;
			RenderGraph::BufferRef ref;
			const ID3D11ShaderResourceView* view = nullptr;
			std::uint32_t channel = 0;
			std::weak_ptr<const void> source;  // the import
			std::uint32_t sourceIndex = 0;     // its heap slot
			std::uint64_t texels = 0;          // of its finest loaded mip, for the frame's budget
			Replies* replies = nullptr;
			std::atomic<bool> built{ false };
		};

		static HeightBounds& Get();

		/** @brief Makes the build pass's client. Without it Request answers null. */
		void Setup();

		/** @brief Any thread. Pyramids for the parallax textures (red) and for the environment masks (alpha). */
		void SetWanted(bool a_parallax, bool a_masks);
		/** @brief Any thread. Moves when SetWanted changed something, so the askers ask again. */
		std::uint32_t WantedSerial() const { return wantedSerial.load(std::memory_order_acquire); }

		/**
		 * @brief Scene lane. The pyramid of a_view's channel (0 or 3) for the import a_owner at heap slot a_index, which holds a_view. A new one is
		 * answered into a_replies, which must outlive it. Null when the texture can't have one, its kind is not wanted, or there is no storage.
		 */
		std::shared_ptr<const Pyramid> Request(ID3D11ShaderResourceView* a_view, const std::shared_ptr<const void>& a_owner, std::uint32_t a_index,
			std::uint32_t a_channel, Replies& a_replies);

		/** @brief Any thread. */
		std::string Describe() const;

	private:
		HeightBounds() = default;
		/** @brief Scene lane. Null when a new buffer can't be made. */
		std::shared_ptr<Chunk> Place(std::uint32_t& a_place);

		std::atomic<std::uint32_t> wanted{ 0b1001 };  // a bit per channel
		std::atomic<std::uint32_t> wantedSerial{ 0 };
		std::atomic<bool> ready{ false };

		// The scene lane's.
		std::vector<std::shared_ptr<Chunk>> chunks;
		ankerl::unordered_dense::map<std::pair<const void*, std::uint32_t>, std::weak_ptr<Pyramid>> live;  // by import and channel
		std::size_t liveSweep = 0;
		std::uint64_t failedIn = 0;  // the load in which there was no memory for a chunk, plus one: the next load tries again

		struct Build;
	};
}
