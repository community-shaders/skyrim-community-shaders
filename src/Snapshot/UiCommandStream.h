#pragma once

#include <atomic>
#include <memory>

namespace RenderGraph::Engine::Scaleform
{
	class UiStream;
}

namespace Snapshot
{
	/**
	 * @brief A snapshot's UI command stream: GFx's renderer calls of the game update (EnginePorts/Scaleform/UiStream.h). A routed update records it before
	 * the publish (Scaleform::ProduceUi). An update the game thread renders, or a routed one whose menus draw engine work, records it inside its render,
	 * after the publish.
	 */
	struct UiCommandStream
	{
		/** @brief Once. UI producer. */
		void Set(std::shared_ptr<const RenderGraph::Engine::Scaleform::UiStream> a_stream) const { stream.store(std::move(a_stream), std::memory_order_release); }

		std::shared_ptr<const RenderGraph::Engine::Scaleform::UiStream> Take() const { return stream.exchange(nullptr, std::memory_order_acq_rel); }

		/** @brief Null before the update's DrawInterface finished it, or when GFx drew nothing. */
		std::shared_ptr<const RenderGraph::Engine::Scaleform::UiStream> Get() const { return stream.load(std::memory_order_acquire); }

	private:
		// Set once and taken once per snapshot, so at most two threads meet at the lock MSVC's version keeps for the exchange.
		mutable std::atomic<std::shared_ptr<const RenderGraph::Engine::Scaleform::UiStream>> stream;
	};
}
