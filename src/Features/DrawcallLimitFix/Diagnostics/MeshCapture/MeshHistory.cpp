#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "Globals.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "State.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <type_traits>

namespace DCLF::Diagnostics::MeshHistory
{
	namespace
	{
		/**
		 * @brief The last Capacity events of one writer. Memory is made as the first events need it.
		 * One thread writes. Read, on any thread, may copy an event that is being replaced, and then drops it. That is a formal data race,
		 * accepted for a diagnostic.
		 */
		template <class T, std::size_t Capacity>
		class EventRing
		{
			static_assert((Capacity & (Capacity - 1)) == 0);
			static_assert(std::is_trivially_copyable_v<T>, "a torn copy must be harmless to drop");

		public:
			void Push(const T& a_event)
			{
				const auto at = written.load(std::memory_order_relaxed);
				auto& chunk = chunks[(at & (Capacity - 1)) / kChunk];
				if (!chunk)
					chunk = std::make_unique_for_overwrite<Chunk>();
				(*chunk)[at % kChunk] = a_event;
				written.store(at + 1, std::memory_order_release);
			}

			/** @brief The events, oldest first. a_lost: how many were replaced since the start. */
			std::vector<T> Read(std::uint64_t& a_lost) const
			{
				const auto end = written.load(std::memory_order_acquire);
				std::uint64_t first = end > Capacity ? end - Capacity : 0;
				std::vector<T> read;
				read.reserve(static_cast<std::size_t>(end - first));
				for (auto i = first; i < end; ++i)
					read.push_back((*chunks[(i & (Capacity - 1)) / kChunk])[i % kChunk]);
				const auto now = written.load(std::memory_order_acquire) + 1;
				const auto safe = now > Capacity ? now - Capacity : 0;
				if (safe > first) {
					read.erase(read.begin(), read.begin() + static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(safe - first, read.size())));
					first = safe;
				}
				a_lost = first;
				return read;
			}
			std::size_t Bytes() const
			{
				const auto used = std::min<std::uint64_t>(written.load(std::memory_order_acquire), Capacity);
				return static_cast<std::size_t>((used + kChunk - 1) / kChunk) * sizeof(Chunk);
			}

		private:
			static constexpr std::size_t kChunk = std::min<std::size_t>(Capacity, 4096);
			using Chunk = std::array<T, kChunk>;
			std::array<std::unique_ptr<Chunk>, Capacity / kChunk> chunks;
			std::atomic<std::uint64_t> written{ 0 };
		};

		auto& Shapes()
		{
			static auto* ring = new EventRing<ShapeEvent, std::size_t(1) << 16>();
			return *ring;
		}

		// The scene lane's: the mesh each shape was last captured with. An attach reads a shape several times over, and only a change is news.
		ankerl::unordered_dense::map<const void*, std::pair<std::uint64_t, std::uint64_t>>& LastCaptured()
		{
			static auto* last = new ankerl::unordered_dense::map<const void*, std::pair<std::uint64_t, std::uint64_t>>();
			return *last;
		}

		std::uint32_t FrameNow() { return globals::state ? static_cast<std::uint32_t>(globals::state->frameCountAtomic.load(std::memory_order_relaxed)) : 0u; }
	}

	void NoteCapture(const SceneRenderer::SceneCapture::Records& a_records)
	{
		namespace Buffers = ::RenderGraph::Engine::Buffers;
		const auto frame = FrameNow();
		// A record holds its buffers, so they are alive here.
		for (const auto& g : a_records.geometries) {
			const std::pair mesh{ Buffers::ContentsOf(g.vertexBuffer), Buffers::ContentsOf(g.indexBuffer) };
			const auto [last, first] = LastCaptured().try_emplace(g.key, mesh);
			if (!first && std::exchange(last->second, mesh) == mesh)
				continue;
			Shapes().Push({ .shape = g.key, .vertices = mesh.first, .indices = mesh.second, .sequence = a_records.sequence, .frame = frame, .what = ShapeEvent::What::Captured, .vertexCount = g.vertexCount, .indexCount = g.triangleCount * 3u });
		}
	}

	void NoteUpdate(const void* a_shape)
	{
		Shapes().Push({ .shape = a_shape, .frame = FrameNow(), .what = ShapeEvent::What::Updated });
	}

	void NoteDetach(std::span<RE::BSGeometry* const> a_shapes)
	{
		const auto frame = FrameNow();
		for (const auto* shape : a_shapes) {
			LastCaptured().erase(shape);
			Shapes().Push({ .shape = shape, .frame = frame, .what = ShapeEvent::What::Detached });
		}
	}

	void NoteSlot(const MeshSlotWritten& a_event)
	{
		Shapes().Push({ .shape = a_event.shape, .vertices = GpuResources::ContentsOf(a_event.vertexOwner), .indices = a_event.buffers.indexContents, .frame = FrameNow(), .what = a_event.object == ~0u ? ShapeEvent::What::SlotGiven : ShapeEvent::What::Drawn, .vertexCount = a_event.buffers.vertexCount, .indexCount = a_event.buffers.indexCount, .object = a_event.object, .slot = a_event.slot });
	}

	std::vector<ShapeEvent> ShapeEvents(std::uint64_t& a_lost) { return Shapes().Read(a_lost); }

	std::uint64_t MemoryBytes() { return Shapes().Bytes(); }
}
