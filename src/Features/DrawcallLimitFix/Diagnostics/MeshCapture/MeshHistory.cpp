#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "Globals.h"
#include "EnginePorts/Buffers/GeometryHistory.h"
#include "State.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics::MeshHistory
{
	namespace
	{
		using PoolRing = ::RenderGraph::Engine::Buffers::EventRing<PoolEvent, std::size_t(1) << 17>;
		using RangeRing = ::RenderGraph::Engine::Buffers::EventRing<RangeEvent, std::size_t(1) << 15>;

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

	std::vector<PoolEvent> PoolEvents(std::uint64_t& a_lost) { return Pool().Read(a_lost); }
	std::vector<RangeEvent> RangeEvents(std::uint64_t& a_lost) { return Ranges().Read(a_lost); }

	std::uint64_t MemoryBytes() { return PoolRing::Bytes() + RangeRing::Bytes(); }
}
