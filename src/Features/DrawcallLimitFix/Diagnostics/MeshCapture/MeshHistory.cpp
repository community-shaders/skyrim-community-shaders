#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "Globals.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Buffers/GeometryHistory.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "State.h"

#include <ankerl/unordered_dense.h>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics::MeshHistory
{
	namespace
	{
		using PoolRing = ::RenderGraph::Engine::Buffers::EventRing<PoolEvent, std::size_t(1) << 17>;
		using RangeRing = ::RenderGraph::Engine::Buffers::EventRing<RangeEvent, std::size_t(1) << 15>;

		using ShapeRing = ::RenderGraph::Engine::Buffers::EventRing<ShapeEvent, std::size_t(1) << 19>;

		ShapeRing& Shapes()
		{
			static auto* ring = new ShapeRing();
			return *ring;
		}
		// The scene lane's: the mesh each shape was last captured with. An attach reads a shape several times over, and only a change is news.
		ankerl::unordered_dense::map<const void*, std::pair<std::uint64_t, std::uint64_t>>& LastCaptured()
		{
			static auto* last = new ankerl::unordered_dense::map<const void*, std::pair<std::uint64_t, std::uint64_t>>();
			return *last;
		}
		PoolRing& Pool()
		{
			static auto* ring = new PoolRing();
			return *ring;
		}
		RangeRing& Ranges()
		{
			static auto* ring = new RangeRing();
			return *ring;
		}

		std::uint32_t FrameNow() { return globals::state ? static_cast<std::uint32_t>(globals::state->frameCountAtomic.load(std::memory_order_relaxed)) : 0u; }
	}

	void NotePool(const Draws::IndexRanges::Update& a_update, const Draws::IndexRanges& a_pool)
	{
		if (a_update.notes.empty() && !a_update.relaidOut)
			return;
		auto& ring = Pool();
		const auto frame = FrameNow();
		const auto copies = static_cast<std::uint32_t>(a_update.copies.size());
		using What = Draws::IndexRanges::Note::What;
		const auto push = [&](const Draws::IndexRanges::Note& a_note) {
			const auto what = a_note.what == What::Given ? PoolEvent::What::Given : a_note.what == What::Released ? PoolEvent::What::Released :
			                                                                                                        PoolEvent::What::Waiting;
			ring.Push({ a_note.contents, frame, what, a_note.slot, a_note.first, a_note.count, copies });
		};
		// An update releases, then lays out again, then gives out.
		for (const auto& note : a_update.notes)
			if (note.what == What::Released)
				push(note);
		if (a_update.relaidOut)
			ring.Push({ 0, frame, PoolEvent::What::RelaidOut, static_cast<std::uint32_t>(a_pool.slots.size()), a_pool.end, 0, copies });
		else if (a_update.allFirsts)
			ring.Push({ 0, frame, PoolEvent::What::Rebuilt, static_cast<std::uint32_t>(a_pool.slots.size()), a_pool.end, 0, copies });
		for (const auto& note : a_update.notes)
			if (note.what != What::Released)
				push(note);
	}

	void NoteEntryRanges(const void* a_shape, std::span<const Api::EntryRange> a_ranges)
	{
		RangeEvent event{ .shape = a_shape, .frame = FrameNow(), .ranges = static_cast<std::uint32_t>(a_ranges.size()) };
		for (const auto& range : a_ranges) {
			event.indices += range.indexCount;
			event.end = std::max(event.end, range.firstIndex + range.indexCount);
		}
		if (!a_ranges.empty()) {
			event.first = a_ranges[0].firstIndex;
			event.firstCount = a_ranges[0].indexCount;
		}
		Ranges().Push(event);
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
			Shapes().Push({ .shape = g.key, .vertices = mesh.first, .indices = mesh.second, .sequence = a_records.sequence, .frame = frame,
				.what = a_records.loaded ? ShapeEvent::What::CapturedAtLoad : ShapeEvent::What::Captured, .vertexCount = g.vertexCount, .indexCount = g.triangleCount * 3u });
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
		Shapes().Push({ .shape = a_event.shape, .vertices = GpuResources::ContentsOf(a_event.vertexOwner), .indices = a_event.buffers.indexContents, .frame = FrameNow(),
			.what = a_event.object == ~0u ? ShapeEvent::What::SlotGiven : ShapeEvent::What::Drawn, .vertexCount = a_event.buffers.vertexCount, .indexCount = a_event.buffers.indexCount,
			.object = a_event.object, .slot = a_event.slot });
	}

	std::vector<ShapeEvent> ShapeEvents(std::uint64_t& a_lost) { return Shapes().Read(a_lost); }
	std::vector<PoolEvent> PoolEvents(std::uint64_t& a_lost) { return Pool().Read(a_lost); }
	std::vector<RangeEvent> RangeEvents(std::uint64_t& a_lost) { return Ranges().Read(a_lost); }

	std::uint64_t MemoryBytes() { return PoolRing::Bytes() + RangeRing::Bytes() + ShapeRing::Bytes(); }
}
