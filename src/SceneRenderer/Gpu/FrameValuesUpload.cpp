// The frame values' upload job: gathers the sampled rows, scatters them to the row sets and blends the drawn rows to presentation time.

#include "Features/DrawcallLimitFix/Diagnostics/Capture/PoseCapture.h"
#include "PoseWatch.h"
#include "SceneRenderer/Gpu/FrameValuesImpl.h"

namespace SceneRenderer
{
	namespace
	{
		/**
		 * @brief The bytes to ask for a scatter staging area of @p a_bytes: up to a part, the bytes (the arena rounds them to a power
		 * of two), past it whole parts. Past a part the area is split in parts of one size, which any area's empty chunks fit.
		 */
		std::uint64_t StagingBytes(std::uint64_t a_bytes)
		{
			using FrameValuesScatter::kStagingPartBytes;
			return a_bytes <= kStagingPartBytes ? a_bytes : (a_bytes + kStagingPartBytes - 1) / kStagingPartBytes * kStagingPartBytes;
		}

		/** @brief Owns a split staging area's regions. */
		struct PartsHolder
		{
			std::vector<RenderGraph::Staging> parts;
		};
	}

	namespace
	{
		/** @brief The bytes a kept array copied whole so far, because a view held it when a build first wrote it. */
		template <class... Rows>
		std::uint64_t CopiedBytes(const Rows&... a_rows)
		{
			return (a_rows.CopyStats().bytesCopied + ...);
		}
	}

	void FrameValues::Impl::BeginProbe(const Job& a_job)
	{
		probedAt = 0;
		if (!StallProbe::On())
			return;
		probed = {};
		probed.seq = a_job.seq;
		probed.kickNs = a_job.kickNs;
		probed.dispatchNs = a_job.dispatchNs;
		probed.startNs = probedAt = StallProbe::ClockNs();
		probed.cycles = StallProbe::ThreadCycles();
	}

	void FrameValues::Impl::EndProbe()
	{
		if (!probedAt)
			return;
		EndStep(StallProbe::ValuesStep::Publish);
		probed.endNs = probedAt;
		probed.cycles = StallProbe::ThreadCycles() - probed.cycles;
		probed.cpu = ::GetCurrentProcessorNumber();
		StallProbe::OnValuesJob(probed);
		probedAt = 0;
	}

	void FrameValues::Impl::RunUpload(Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues");
		using Step = StallProbe::ValuesStep;
		BeginProbe(a_job);
		WaitTurn(a_job.chain);
		EndStep(Step::Turn);
		const std::uint64_t copiedBefore = probedAt ? CopiedBytes(drawn.rows, drawn.palettes, drawn.shading) : 0;
		const std::uint64_t runsBefore = runs.load(std::memory_order_relaxed), bytesBefore = bytes.load(std::memory_order_relaxed);
		// It reads only sampled rows and render-side state, never the engine.
		// The last upload's sends are in the versions only if an epoch took its scatter. Otherwise they are sent again.
		for (std::size_t b = 0; b < pending.size(); ++b) {
			if (a_job.lastScattered && pending[b].valid)
				confirmed[b] = pending[b];
			pending[b].valid = false;
		}
		if (a_job.lastScattered && pendingOwners)
			confirmedOwners = pendingOwners;
		pendingOwners.reset();
		// The versions' shading rows name these until the job's scatter replaces them.
		if (confirmedOwners)
			a_job.fieldResources->push_back(confirmedOwners);
		// A late twin keeps the journal only while the late poses run, or every upload in between would read its history.
		const bool lateCounted = a_job.latePlan || lastUploadLate;
		lastUploadLate = a_job.latePlan != nullptr;
		drawnFloors = DrawnFloors(a_job, lateCounted);
		// A row set's journal keeps what its version lacks. The game-side samples until the next upload open at the same floor.
		for (std::size_t i = 0; i < a_job.registered.size(); ++i)
			registered[i].sampleFloor = a_job.registered[i].oldestContentEpoch = HeldEpoch(a_job, kFrameValueBuffers + i);
		const auto start = std::chrono::steady_clock::now();
		try {
			// Each upload opens its own builds of the drawn rows, so what it applies and marks is a new content epoch every version is sent.
			OpenDrawnBuilds(drawnFloors);
			EndStep(Step::Open);
			// Only forced early applies (kMaxStaged) can have sent a later ticket's rows than this render's.
			if (drawn.applied > a_job.ticketSample)
				++aheadUploads;
			const std::uint64_t appliedSeq = drawn.applied;
			ApplyStaged(a_job.ticketSample);
			EndStep(Step::Apply);
			if (!staged.empty())
				++heldBack;
			// The late copies' rows of the last upload go back to the plain rows in the versions that held them.
			MarkLateDirty();
			DrawStill();
			EndStep(Step::Still);
			BlendDrawn(a_job);
			EndStep(Step::Blend);
			TurnDrawn(a_job);
			EndStep(Step::Billboards);
			ExpandHeld(a_job, drawn.applied == appliedSeq);
			EndStep(Step::Held);
			if (PoseCapture::Recording())
				CapturePoses(a_job);
			const auto& out = drawn.rows.Get();
			if (StallProbe::On()) {
				MeasureDrawnBodies(a_job.seq, drawn.palettes.Get());
				if (PoseWatch::On())
					MeasureSkinSeams(drawn.palettes.Get());
			}
			EndStep(Step::Probe);
			StoreLiveSpheres(a_job, out);
			EndStep(Step::Live);
			StoreForwardRows(a_job, out);
			EndStep(Step::Forward);
			PostSnapshotSpheres(a_job, out);
			EndStep(Step::Spheres);
			{
				DCLF_ZONE("CS.DCLF.FV.S.OnSampled");
				Direct::OnFrameValuesSampled(a_job.seq, std::span<const BindlessPlacement>(out));
			}
			{
				DCLF_ZONE("CS.DCLF.FV.S.RenderSidePools");
				std::size_t probedPools = 0;
				ForEachRegistered(a_job, Pools::RenderSide, [&](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) {
					const auto began = probedAt ? StallProbe::ClockNs() : 0;
					a_entry.sample(a_producer);
					if (const auto p = probedPools++; began && p < StallProbe::kValuesPools) {
						StallProbe::NameValuesPool(p, a_entry.name.c_str());
						probed.poolNs[p] = StallProbe::ClockNs() - began;
					}
				});
			}
			EndStep(Step::Pools);
			if (a_job.latePlan)
				BuildLateRows(a_job);
			EndStep(Step::Late);
			Upload(a_job);
			EndStep(Step::Write);
			uploadUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		} catch (const std::exception& e) {
			if (failures++ == 0)
				logger::error("[DCLF] frame values {} failed: {}; the frame draws the rows its buffers held", a_job.seq, e.what());
		}
		// A failed job may not have published the frame's CullFrame. Recorders of its forward draws wait for the culls it starts.
		Direct::SettleCullFrame(a_job.cullPromise);
		// Always signal, from the CPU: the frame's scatters wait for it. A failed job's header still says nothing to copy.
		if (!a_job.timeline || !*a_job.timeline || (*a_job.timeline)->HostSignal(a_job.seq) != rhi::Result::Ok)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("frame values {} could not signal the frame's wait; the GPU would wait for it forever", a_job.seq));
		const auto total = std::exchange(pendingSampleUs, 0) +
		                   static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		for (auto max = maxTotalUs.load(std::memory_order_relaxed); total > max && !maxTotalUs.compare_exchange_weak(max, total, std::memory_order_relaxed);) {}
		++frames;
		renderRows = drawn.rows.Shared();
		renderPalettes = drawn.palettes.Shared();
		renderShading = drawn.shading.Shared();
		renderNewest = std::exchange(newest, nullptr);
		done.store(a_job.seq, std::memory_order_release);
		done.notify_all();
		if (probedAt) {
			probed.copiedKb = static_cast<std::uint32_t>((CopiedBytes(drawn.rows, drawn.palettes, drawn.shading) - copiedBefore) / 1024);
			probed.runs = static_cast<std::uint32_t>(runs.load(std::memory_order_relaxed) - runsBefore);
			probed.sentKb = static_cast<std::uint32_t>((bytes.load(std::memory_order_relaxed) - bytesBefore) / 1024);
		}
		EndProbe();
		EndTurn(a_job.chain);
	}

	// Catch the leased backing up with the journal's runs since its content. No frame reads it before the one that leased it,
	// and that frame waits for this producer's signal.
	namespace
	{
		/** @brief Replaces the bytes of a_ranges that a_overrides cover. Both sorted; the overrides disjoint. */
		void SpliceOverrides(std::vector<org::StreamingUploadRange>& a_ranges, std::span<const org::StreamingUploadRange> a_overrides,
			std::vector<org::StreamingUploadRange>& a_spliced)
		{
			a_spliced.clear();
			for (const auto& range : a_ranges) {
				std::size_t at = range.dstOffset;
				const std::size_t end = range.dstOffset + range.size;
				const auto piece = [&](std::size_t a_from, std::size_t a_to) {
					if (a_from < a_to)
						a_spliced.push_back({ static_cast<const std::byte*>(range.data) + (a_from - range.dstOffset), a_to - a_from, a_from });
				};
				auto it = std::ranges::upper_bound(a_overrides, at, std::less{}, [](const org::StreamingUploadRange& a_range) { return a_range.dstOffset + a_range.size; });
				for (; it != a_overrides.end() && it->dstOffset < end; ++it) {
					piece(at, std::min(end, it->dstOffset));
					at = std::max(at, it->dstOffset + it->size);
				}
				piece(at, end);
			}
			a_spliced.insert(a_spliced.end(), a_overrides.begin(), a_overrides.end());
			a_ranges.swap(a_spliced);
		}
	}

	std::optional<std::uint64_t> FrameValues::Impl::HeldEpoch(const Job& a_job, std::size_t a_buffer) const
	{
		const auto& held = confirmed[a_buffer];
		if (!held.valid || !a_job.targets[a_buffer].serial || held.serial != a_job.targets[a_buffer].serial)
			return std::nullopt;
		return held.epoch;
	}

	void FrameValues::Impl::GatherPool(const Job& a_job, std::size_t a_pool, std::uint64_t a_contentEpoch, const void* a_view, Api::FrameRowSetProducer::EmitRowsFn a_emit)
	{
		const std::size_t b = kFrameValueBuffers + a_pool;
		const auto& target = a_job.targets[b];
		if (!target.ref || !target.units || !a_job.header)
			return;
		// A version the confirmed upload did not fill is written whole. The emit stops at the version's rows; the rest wait for a bigger one.
		const std::uint64_t from = sendWhole ? 0 : HeldEpoch(a_job, b).value_or(0);
		auto& ranges = gatherRanges;
		ranges.clear();
		auto put = [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { ranges.push_back({ a_data, a_bytes, a_offset }); };
		using Put = decltype(put);
		const Api::FrameRowSetProducer::RowSink sink{ &put, [](void* a_owner, const void* a_data, std::size_t a_bytes, std::size_t a_offset) {
															(*static_cast<Put*>(a_owner))(a_data, a_bytes, a_offset);
														} };
		const Api::FrameRowSetProducer::SendTarget sendTarget{ target.address, target.units };
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.Emit");
			a_emit(a_view, from, sendTarget, sink);
		}
		auto& pool = registered[a_pool].sent;
		for (const auto& range : ranges) {
			scatterPieces.push_back({ static_cast<std::uint32_t>(b), range.data, range.size, range.dstOffset });
			pool.bytes += range.size;
			bytes += range.size;
		}
		pool.runs += ranges.size();
		runs += ranges.size();
		pending[b] = { target.serial, a_contentEpoch, false };
		gathered |= std::uint64_t(1) << b;
	}

	// Emitted from the rows themselves. No producer writes them until the scatter's staging holds them.
	template <class T>
	void FrameValues::Impl::Gather(const Job& a_job, FrameValueBuffer a_buffer, const KeptWholeArray<T>& a_rows, std::span<const org::StreamingUploadRange> a_overrides)
	{
		const auto b = static_cast<std::size_t>(a_buffer);
		const auto& target = a_job.targets[b];
		if (!target.ref || !target.units || !a_job.header)
			return;
		// A version the confirmed upload did not fill, a new one after a growth or shrink, is written whole.
		const auto& held = confirmed[b];
		const std::uint64_t from = !sendWhole && held.valid && held.serial == target.serial ? held.epoch : 0;
		if (a_rows.Size() > target.units)
			rowsPastVersion += a_rows.Size() - target.units;
		auto& ranges = gatherRanges;
		ranges.clear();
		a_rows.Emit(from, [&](const void* a_data, std::size_t a_bytes, std::size_t a_offset) { ranges.push_back({ a_data, a_bytes, a_offset }); },
			static_cast<std::size_t>(target.units));
		if (!a_overrides.empty())
			SpliceOverrides(ranges, a_overrides, splicedRanges);
		auto& pool = builtInSent[b % kBuiltInPools];
		for (const auto& range : ranges) {
			scatterPieces.push_back({ static_cast<std::uint32_t>(b), range.data, range.size, range.dstOffset });
			pool.bytes += range.size;
			bytes += range.size;
		}
		pool.runs += ranges.size();
		runs += ranges.size();
		pending[b] = { target.serial, a_rows.ContentEpoch(), false };
		gathered |= std::uint64_t(1) << b;
	}

	std::array<std::optional<std::uint64_t>, FrameValues::kBuiltInPools> FrameValues::Impl::DrawnFloors(const Job& a_job, bool a_lateCounted) const
	{
		const auto holds = [&](FrameValueBuffer a_buffer) -> std::optional<std::uint64_t> {
			const auto b = static_cast<std::size_t>(a_buffer);
			const auto& held = confirmed[b];
			if (!held.valid || !a_job.targets[b].serial || held.serial != a_job.targets[b].serial)
				return std::nullopt;  // written whole next, so it needs no history
			return held.epoch;
		};
		const auto lower = [](std::optional<std::uint64_t> a_a, std::optional<std::uint64_t> a_b) {
			return a_a && a_b ? std::optional(std::min(*a_a, *a_b)) : (a_a ? a_a : a_b);
		};
		std::array<std::optional<std::uint64_t>, kBuiltInPools> floors;
		floors[kPlacements] = holds(FrameValueBuffer::Placements);
		floors[kPalettes] = holds(FrameValueBuffer::Palettes);
		floors[kShading] = holds(FrameValueBuffer::Shading);
		if (a_lateCounted) {
			floors[kPlacements] = lower(floors[kPlacements], holds(FrameValueBuffer::PlacementsLate));
			floors[kPalettes] = lower(floors[kPalettes], holds(FrameValueBuffer::PalettesLate));
		}
		return floors;
	}

	FrameValues::Impl::ScatterBound FrameValues::Impl::FullBound(const FrameValueTargets& a_targets)
	{
		using namespace FrameValuesScatter;
		// No send passes its version's rows and a version's pieces do not overlap, so the scattered versions' bytes hold any upload's
		// rows. A piece takes a table entry for each kChunkBytes it spans and pads to 16 bytes. The spare entries, 4096 and one for
		// every 4 KB of rows, hold a delta's runs with room and a whole send's at least twice over; a delta with more runs goes whole.
		ScatterBound bound;
		std::uint64_t versionBytes = 0;
		for (std::size_t b = 0; b < a_targets.size(); ++b) {
			const auto& target = a_targets[b];
			if (!target.ref || !target.units || !Scattered(b))
				continue;
			const std::uint64_t bytes = (target.bytes + 15) & ~std::uint64_t(15);
			versionBytes += bytes;
			bound.entries += (bytes + kChunkBytes - 1) / kChunkBytes;
		}
		bound.entries += 4096 + versionBytes / 4096;
		bound.dataBytes = versionBytes + bound.entries * 16;
		return bound;
	}

	FrameValuesScatter::Layout FrameValues::Impl::LayoutAt(std::uint64_t a_at, std::uint64_t a_entries, std::uint64_t a_dataBytes)
	{
		FrameValuesScatter::Layout layout;
		layout.tableAt = static_cast<std::uint32_t>((a_at + 15) & ~std::uint64_t(15));
		layout.tableEntries = static_cast<std::uint32_t>(a_entries);
		layout.dataAt = layout.tableAt + a_entries * sizeof(FrameValuesScatter::Chunk);
		layout.dataBytes = a_dataBytes;
		return layout;
	}

	RenderGraph::Staging FrameValues::Impl::AcquireParts(std::string_view a_area, FrameValuesScatter::Layout& a_layout, std::uint64_t a_bytes,
		org::FrameArena::OversizeMemory a_memory, StagingParts& a_parts)
	{
		using namespace FrameValuesScatter;
		a_parts.clear();
		a_bytes = (std::max)(a_bytes, a_layout.Bytes());
		if (a_bytes <= kStagingPartBytes) {
			auto region = ::RenderGraph::AcquireStaging(a_area, a_bytes, a_memory);
			a_parts.push_back(region.get());
			return region;
		}
		// Each region after the first may leave up to a chunk unused at the end of the one before it, since a chunk's rows stay in
		// one region: those regions count kChunkBytes less. Whole parts of a_bytes hold that much less, and at least the layout's rows.
		const std::uint64_t whole = a_bytes / kStagingPartBytes;
		const std::uint64_t wanted = (std::max)(a_layout.dataBytes, a_bytes - a_layout.dataAt - (whole > 0 ? whole - 1 : 0) * kChunkBytes);
		const std::uint64_t first = (std::max)(kStagingPartBytes, (a_layout.dataAt + kChunkBytes + 255) & ~std::uint64_t(255));
		auto holder = std::make_shared<PartsHolder>();
		holder->parts.push_back(::RenderGraph::AcquireStaging(a_area, first, a_memory));
		std::uint64_t rows = first - a_layout.dataAt;
		while (rows < wanted) {
			holder->parts.push_back(::RenderGraph::AcquireStaging(a_area, kStagingPartBytes, a_memory));
			rows += kStagingPartBytes - kChunkBytes;
		}
		for (const auto& part : holder->parts)
			a_parts.push_back(part.get());
		a_layout.dataBytes = rows;
		const auto* front = holder->parts.front().get();
		return RenderGraph::Staging(std::move(holder), front);
	}

	void FrameValues::Impl::ReserveStaging(Job& a_job)
	{
		using namespace FrameValuesScatter;
		namespace Retirement = ::RenderGraph::Frame::Retirement;
		const auto full = FullBound(a_job.targets);
		// An overflow region comes back from the upload it was lent to once that upload is done. When it wrote there, its frame's scatter,
		// submitted by now, reads it until the GPU passes this point.
		OverflowSlot* free = nullptr;
		const std::uint64_t completed = Retirement::Clock()->Completed();
		for (auto& slot : overflowSlots) {
			if (slot.lentTo && done.load(std::memory_order_acquire) >= slot.lentTo) {
				if (slot.usedBy.load(std::memory_order_acquire) == slot.lentTo)
					slot.busyUntil = Retirement::SubmittedPoint();
				slot.lentTo = 0;
			}
			if (!free && !slot.lentTo && completed >= slot.busyUntil)
				free = &slot;
		}
		const bool lend = free != nullptr;
		if (lend) {
			// Made again with half again the bound when the set outgrew it, or when it is over three times the bound. A free one is not
			// read any more. It is in host memory: it holds the bound, about the scattered versions' size, and only a load's whole
			// writes or a burst use it.
			auto& slot = *free;
			const bool outgrown = slot.layout.tableEntries < full.entries || slot.layout.dataBytes < full.dataBytes;
			const bool oversized = slot.layout.Bytes() > 3 * LayoutAt(0, full.entries, full.dataBytes).Bytes();
			if (!slot.region || outgrown || oversized) {
				slot.layout = LayoutAt(0, full.entries + full.entries / 2, full.dataBytes + full.dataBytes / 2);
				slot.region = AcquireParts("frame values scatter overflow", slot.layout, StagingBytes(slot.layout.Bytes()), org::FrameArena::OversizeMemory::Host, slot.parts);
				std::uint64_t total = 0;
				for (const auto& other : overflowSlots)
					total += other.region ? other.layout.Bytes() : 0;
				overflowSize.store(total, std::memory_order_relaxed);
			}
			a_job.overflow = slot.region;
			a_job.overflowParts = slot.parts;
			a_job.overflowLayout = slot.layout;
			a_job.overflowSlot = static_cast<std::size_t>(&slot - overflowSlots.data());
			slot.lentTo = a_job.seq;
		} else {
			fullReservations.fetch_add(1, std::memory_order_relaxed);
		}
		// The own region: twice the larger of the last window's and this window's peak, at least 1 MB of rows and 1024 entries, at
		// most the bound. Without the overflow it holds the bound.
		if (++needWindowKicks >= 128) {
			needWindowKicks = 0;
			needDataLast = needData.exchange(0, std::memory_order_relaxed);
			needEntriesLast = needEntries.exchange(0, std::memory_order_relaxed);
		}
		const std::uint64_t headerBytes = HeaderBytes(a_job.targets.size());
		std::uint64_t entries = full.entries, dataBytes = full.dataBytes;
		if (lend) {
			const auto peakData = (std::max)(needDataLast, needData.load(std::memory_order_relaxed));
			const auto peakEntries = (std::max)(needEntriesLast, needEntries.load(std::memory_order_relaxed));
			dataBytes = std::clamp<std::uint64_t>(2 * peakData, std::min<std::uint64_t>(1u << 20, full.dataBytes), full.dataBytes);
			entries = std::clamp<std::uint64_t>(2 * peakEntries, std::min<std::uint64_t>(1024, full.entries), full.entries);
		}
		a_job.layout = LayoutAt(headerBytes, entries, dataBytes);
		// A step goes up at once and down only after kStepDownKicks kicks in a row fit a lower one. The size swings between
		// steps as the windows' peaks change; going down at once would leave the larger step's chunks empty, the arena would free
		// them, and the next swing up would make them again (on D3D12 each is a committed buffer, several ms to make or release).
		constexpr std::uint32_t kStepDownKicks = 600;
		std::uint64_t step = StagingBytes(a_job.layout.Bytes());
		if (step >= stagingStep || ++lowerStepKicks >= kStepDownKicks) {
			stagingStep = step;
			lowerStepKicks = 0;
		} else {
			step = stagingStep;
		}
		a_job.header = AcquireParts("frame values scatter", a_job.layout, step, kStagingMemory, a_job.headerParts);
		// Past three quarters of a split step, half again its parts are made ahead on a background worker, empty. A larger step then
		// takes parts that exist, and their driver allocations (a few ms each on D3D12) leave this thread.
		if (step > kStagingPartBytes && a_job.layout.Bytes() * 4 > step * 3 && step != prewarmedStep) {
			prewarmedStep = step;
			(void)::RenderGraph::PrewarmStaging("frame values scatter", kStagingPartBytes,
				static_cast<std::uint32_t>(a_job.headerParts.size() / 2 + 1), kStagingMemory);
		}
		const Header written{ .targets = static_cast<std::uint32_t>(a_job.targets.size()) };
		std::memcpy(a_job.header->mapped, &written, sizeof(written));
		auto* refs = reinterpret_cast<RenderGraph::BufferRef*>(a_job.header->mapped + sizeof(Header));
		for (std::size_t b = 0; b < a_job.targets.size(); ++b)
			refs[b] = a_job.targets[b].ref;
		stagingReserved.fetch_add(a_job.layout.Bytes(), std::memory_order_relaxed);
	}

	bool FrameValues::Impl::WriteScatter(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Scatter");
		if (!a_job.header)
			return true;
		using namespace FrameValuesScatter;
		std::uint64_t chunks = 0, dataBytes = 0;
		for (const auto& piece : scatterPieces) {
			chunks += (piece.bytes + kChunkBytes - 1) / kChunkBytes;
			dataBytes += (piece.bytes + 15) & ~std::uint64_t(15);
		}
		const auto raise = [](std::atomic<std::uint64_t>& a_peak, std::uint64_t a_value) {
			for (auto peak = a_peak.load(std::memory_order_relaxed); a_value > peak && !a_peak.compare_exchange_weak(peak, a_value, std::memory_order_relaxed);) {}
		};
		raise(needData, dataBytes);
		raise(needEntries, chunks);
		const auto fits = [&](const Layout& a_layout) { return chunks <= a_layout.tableEntries && dataBytes <= a_layout.dataBytes; };
		const StagingParts* parts = nullptr;
		const Layout* layout = nullptr;
		if (fits(a_job.layout)) {
			parts = &a_job.headerParts;
			layout = &a_job.layout;
		} else if (a_job.overflow && fits(a_job.overflowLayout)) {
			parts = &a_job.overflowParts;
			layout = &a_job.overflowLayout;
			overflowSlots[a_job.overflowSlot].usedBy.store(a_job.seq, std::memory_order_release);
			overflowUploads.fetch_add(1, std::memory_order_relaxed);
		} else {
			return false;
		}
		const auto start = std::chrono::steady_clock::now();
		if (chunks) {
			const auto& regions = *parts;
			auto* table = reinterpret_cast<Chunk*>(regions[0]->mapped + layout->tableAt);
			// The rows follow the table in the first region, then fill each next region from its start. A chunk's rows stay in one
			// region (AcquireParts counted the space that leaves). srcByte counts from the view's start, which is the region's chunk.
			std::size_t part = 0;
			std::uint64_t at = layout->dataAt;
			std::size_t c = 0;
			for (const auto& piece : scatterPieces) {
				for (std::uint64_t copied = 0; copied < piece.bytes; copied += kChunkBytes) {
					const std::uint64_t bytes = (std::min<std::uint64_t>)(kChunkBytes, piece.bytes - copied);
					const std::uint64_t padded = (bytes + 15) & ~std::uint64_t(15);
					if (at + padded > regions[part]->size) {
						if (part + 1 >= regions.size()) {
							logger::error("[DCLF] frame values: the scatter's rows outgrew their {} staging regions", regions.size());
							return false;
						}
						++part;
						at = 0;
					}
					const auto* region = regions[part];
					std::memcpy(region->mapped + at, static_cast<const std::byte*>(piece.data) + copied, bytes);
					table[c++] = { .target = piece.buffer, .dstByte = static_cast<std::uint32_t>(piece.dstOffset + copied),
						.srcByte = static_cast<std::uint32_t>(region->offset + at), .bytes = static_cast<std::uint32_t>(bytes), .view = region->srvIndex };
					at += padded;
				}
			}
			auto* header = reinterpret_cast<Header*>(a_job.header->mapped);
			header->view = regions[0]->srvIndex;
			header->table = static_cast<std::uint32_t>(regions[0]->offset + layout->tableAt);
			// The table, rows and view before the count: the scatter reads the count first.
			std::atomic_thread_fence(std::memory_order_release);
			header->chunks = static_cast<std::uint32_t>(chunks);
		}
		stagingWriteUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		for (std::size_t b = 0; b < pending.size(); ++b)
			if (gathered & (std::uint64_t(1) << b))
				pending[b].valid = true;
		return true;
	}

	namespace
	{
		/** @brief The runs a sampled array's running build changed, and their elements. */
		template <class T>
		void StageRuns(const KeptWholeArray<T>& a_rows, std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, std::vector<T>& a_data)
		{
			// The build opened at its own content epoch (BeginSampledBuild), so the journal holds only this build's entries.
			const auto changes = a_rows.View().changes;
			const auto& elements = a_rows.Get();
			changes.ForEachRun(changes.floor, elements.size(), [&](std::uint64_t a_first, std::uint64_t a_count) {
				a_runs.emplace_back(static_cast<std::uint32_t>(a_first), static_cast<std::uint32_t>(a_count));
				a_data.insert(a_data.end(), elements.begin() + static_cast<std::ptrdiff_t>(a_first), elements.begin() + static_cast<std::ptrdiff_t>(a_first + a_count));
			});
		}

		/** @brief Grows a drawn array to a_count rows, zeroed and marked. */
		template <class T>
		void GrowTo(KeptWholeArray<T>& a_rows, std::size_t a_count)
		{
			if (a_rows.Size() >= a_count)
				return;
			const std::size_t first = a_rows.Size();
			a_rows.Mutable().resize(a_count, T{});
			a_rows.MarkRange(first, a_count - first);
		}

		/** @brief Copies a staged array's runs into a drawn one and marks them. */
		template <class T>
		void CopyRuns(KeptWholeArray<T>& a_rows, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, const std::vector<T>& a_data)
		{
			if (a_runs.empty())
				return;
			auto& out = a_rows.Mutable();
			std::size_t at = 0;
			for (const auto& [first, count] : a_runs) {
				std::copy_n(a_data.begin() + static_cast<std::ptrdiff_t>(at), count, out.begin() + first);
				a_rows.MarkRange(first, count);
				at += count;
			}
		}
	}

	// At the end of each sampling job: what it changed in the sampled rows, for the uploads of its ticket and later ones.
	void FrameValues::Impl::StageSampled(std::uint64_t a_seq, const SampleTimes& a_times)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Stage");
		auto& next = staged.emplace_back();
		next.seq = a_seq;
		next.times = a_times;
		next.rowCount = rows.Size();
		next.paletteCount = palettes.Size();
		next.shadingCount = shading.Size();
		StageRuns(rows, next.rowRuns, next.rowData);
		StageRuns(palettes, next.paletteRuns, next.paletteData);
		StageRuns(shading, next.shadingRuns, next.shadingData);
		next.rowModes.reserve(next.rowData.size());
		next.rowClocks.reserve(next.rowData.size());
		for (const auto& [first, count] : next.rowRuns)
			for (std::uint32_t slot = first; slot < first + count; ++slot) {
				next.rowModes.push_back(slot < rowPrevious.size() ? static_cast<RowPrevious>(rowPrevious[slot]) : kSampledPrevious);
				next.rowClocks.push_back(slot < rowClock.size() ? rowClock[slot] : kNoClock);
				if (slot < rowTurn.size() && rowTurn[slot].turn)
					next.turns.emplace_back(slot, rowTurn[slot]);
				if (slot < rowPrevious.size())
					rowPrevious[slot] = kKeepPrevious;
				if (slot < rowClock.size())
					rowClock[slot] = kNoClock;
			}
		next.blocks = std::exchange(sampledBlocks, {});
		next.held = std::exchange(sampledHeld, {});
		next.retired = std::exchange(sampledRetired, {});
		next.fieldOwners = std::exchange(sampledFieldOwners, {});
	}

	void FrameValues::Impl::OpenDrawnBuilds(const std::array<std::optional<std::uint64_t>, kBuiltInPools>& a_floors)
	{
		const auto open = [&](auto& a_rows, Part a_part) { a_rows.BeginBuild(a_floors[a_part] ? *a_floors[a_part] : a_rows.ContentEpoch()); };
		open(drawn.rows, kPlacements);
		open(drawn.palettes, kPalettes);
		open(drawn.shading, kShading);
	}

	void FrameValues::Impl::ApplyStaged(std::uint64_t a_through)
	{
		const bool native = Snapshot::FrameCamera::Owned();
		while (!staged.empty() && staged.front().seq <= a_through) {
			if (probedAt) {
				++probed.tickets;
				probed.stagedRows += static_cast<std::uint32_t>(staged.front().rowData.size());
				probed.stagedPaletteRows += static_cast<std::uint32_t>(staged.front().paletteData.size());
			}
			ApplyOne(staged.front(), native);
			staged.pop_front();
		}
	}

	// A ticket's staged rows onto the drawn rows. Natively, a continued object's previous transform and palette are what the last upload
	// drew: the drawn row's previous while no upload sent it since, else its current.
	void FrameValues::Impl::ApplyOne(const Staged& a_staged, bool a_native)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Apply");
		const std::size_t heldRows = drawn.rows.Size(), heldPalettes = drawn.palettes.Size();
		GrowTo(drawn.rows, a_staged.rowCount);
		GrowTo(drawn.palettes, a_staged.paletteCount);
		GrowTo(drawn.shading, a_staged.shadingCount);
		if (drawn.rowSerial.size() < drawn.rows.Size())
			drawn.rowSerial.resize(drawn.rows.Size(), 0);
		if (drawn.blockSerial.size() < drawn.palettes.Size() / 2)
			drawn.blockSerial.resize(drawn.palettes.Size() / 2, 0);
		const auto notDrawnSince = [&](std::uint64_t a_serial) { return a_serial > drawn.uploaded; };
		// Owners that left end their blend entries before the ticket's own writes, which may start a new owner's.
		// A retired block's still entries end too: its rows may be placed again at another offset, and DrawStill would copy the old
		// block's halves over the new layout.
		for (const auto& retired : a_staged.retired) {
			if (retired.block) {
				EraseBlockBlends(retired.first, retired.rows);
				EraseMovingBlocks(retired.first, retired.rows, false);
				EraseHeld(retired.first, retired.rows, false);
			} else {
				rowBlends.erase(retired.first);
				EraseTurned(retired.first);
			}
		}
		// The upload after this one sends these rows' spheres.
		const std::uint64_t sphereUpload = done.load(std::memory_order_acquire) + 1;
		// The presentation blend's clocks: this ticket's sample times, and the time before each (a still value holds until then).
		// A ticket kicked from a snapshot with Motion Interpolation off carries no times, so it makes no entries and erases the ones it writes.
		const bool blend = a_native && Snapshot::PresentationClock::Available();
		if (blend) {
			for (std::size_t c = 0; c < appliedTime.size(); ++c)
				if (a_staged.times.clock[c] > appliedTime[c]) {
					appliedBefore[c] = appliedTime[c];
					appliedTime[c] = a_staged.times.clock[c];
				}
			if (a_staged.times.haveCamera) {
				appliedCameraBefore = appliedCamera;
				appliedCamera = a_staged.times.camera;
			}
		}
		// Whether a value with a_clock gets an entry: it has a clock and its ticket a time on it. A first-person member needs only its
		// ticket's camera: its entry also places it by the drawn camera, with Motion Interpolation off too (one sample, no blend).
		const auto blends = [&](std::uint8_t a_clock) {
			const auto clock = a_clock & kClockMask;
			if (!blend || clock == kNoClock)
				return false;
			if (a_clock & kFirstPersonRow)
				return a_staged.times.haveCamera;
			return a_staged.times.clock[clock - 1] > 0.0;
		};

		if (!a_staged.rowRuns.empty()) {
			auto& out = drawn.rows.Mutable();
			std::size_t at = 0, turnAt = 0;
			for (const auto& [first, count] : a_staged.rowRuns) {
				for (std::uint32_t slot = first; slot < first + count; ++slot, ++at) {
					auto& held = out[slot];
					const auto mode = a_native && slot < heldRows ? a_staged.rowModes[at] : kSampledPrevious;
					float previous[sizeof(BindlessPlacement::previousWorld) / sizeof(float)];
					if (mode == kDrawnPrevious)
						std::memcpy(previous, notDrawnSince(drawn.rowSerial[slot]) ? held.previousWorld : held.world, sizeof(previous));
					else if (mode == kKeepPrevious)
						std::memcpy(previous, held.previousWorld, sizeof(previous));
					// What was drawn: the world above, and the bound and sun entry the row held.
					float drawnValue[kRowBlendWidth];
					std::memcpy(drawnValue, previous, sizeof(previous));
					std::memcpy(drawnValue + 12, held.bound, sizeof(held.bound));
					std::memcpy(drawnValue + 16, held.sunEntry, sizeof(held.sunEntry));
					held = a_staged.rowData[at];
					if (mode != kSampledPrevious)
						std::memcpy(held.previousWorld, previous, sizeof(previous));
					const std::uint8_t clockOfRow = a_staged.rowClocks[at];
					const bool firstPersonRow = (clockOfRow & kFirstPersonRow) != 0;
					if (mode == kSampledPrevious) {
						// A new first-person member: its sampled previous is what it starts from.
						std::memcpy(drawnValue, held.previousWorld, sizeof(held.previousWorld));
						std::memcpy(drawnValue + 12, held.bound, sizeof(held.bound));
						std::memcpy(drawnValue + 16, held.sunEntry, sizeof(held.sunEntry));
					}
					// Only a continued row whose previous is what was drawn blends: never a new object, LOD or a particle.
					// A row that lost its clock (its record went) or its owner draws its newest value from here.
					// A first-person member always has an entry while its ticket has a camera, which places it by the drawn camera.
					// Under billboards the turn's matrices blend in the row's place, and the turn writes its transform half.
					const bool turns = turnAt < a_staged.turns.size() && a_staged.turns[turnAt].first == slot;
					if (turns) {
						const auto& [turn, block] = a_staged.turns[turnAt++].second;
						auto& entry = turnedRows[slot];
						entry.block = block;
						const auto before = std::exchange(entry.turn, turn);
						entry.changed = true;
						if (mode == kSampledPrevious)
							entry.drawn = false;
						const bool continues = mode != kSampledPrevious && before && before->size() == turn->size() && PlacementRows::TurnBones(*before) == PlacementRows::TurnBones(*turn);
						if ((continues ? mode == kDrawnPrevious : firstPersonRow) && blends(clockOfRow))
							PushBlend(turnBlends, slot, clockOfRow, PlacementRows::TurnBlendedRows(*turn) * 4, 1, turn->front().data(), (continues ? before : turn)->front().data(), a_staged.times);
						else if (mode != kKeepPrevious)
							turnBlends.erase(slot);
					} else if (!turnedRows.empty())
						EraseTurned(slot);
					bool blending = false;
					if (turns)
						rowBlends.erase(slot);
					else if (blend && (mode == kDrawnPrevious || firstPersonRow) && blends(clockOfRow)) {
						float value[kRowBlendWidth];
						std::memcpy(value, held.world, sizeof(held.world));
						std::memcpy(value + 12, held.bound, sizeof(held.bound));
						std::memcpy(value + 16, held.sunEntry, sizeof(held.sunEntry));
						blending = PushBlend(rowBlends, slot, clockOfRow, kRowBlendWidth, 1, value, drawnValue, a_staged.times);
					} else if (mode != kKeepPrevious && !rowBlends.empty())
						rowBlends.erase(slot);
					// Blending rows stay out of the moving list: the blend step sets their previous.
					if (!turns && !blending && mode == kDrawnPrevious && std::memcmp(held.world, held.previousWorld, sizeof(held.world)) != 0)
						drawn.moving.push_back(slot);
					drawn.rowSerial[slot] = a_staged.seq;
					TrackSphere(sphereUpload, slot, held);
				}
				drawn.rows.MarkRange(first, count);
			}
		}

		// The drawn previous halves are read before the copy overwrites them.
		std::vector<PaletteRow> previousRows;
		if (a_native)
			for (const auto& block : a_staged.blocks) {
				const auto at = PaletteRowsOf(block.offset, block.rows);
				if (!block.drawnPrevious || std::size_t(at.previous) + block.rows > heldPalettes)
					continue;
				const auto& held = drawn.palettes.Get();
				const auto from = held.begin() + (notDrawnSince(drawn.blockSerial[block.offset]) ? at.previous : at.current);
				previousRows.insert(previousRows.end(), from, from + block.rows);
			}
		CopyRuns(drawn.palettes, a_staged.paletteRuns, a_staged.paletteData);
		std::size_t read = 0;
		for (const auto& block : a_staged.blocks) {
			const auto at = PaletteRowsOf(block.offset, block.rows);
			// A skin's rows here now: no held copy may write over them.
			EraseHeld(block.offset, block.rows, false);
			if (block.offset < drawn.blockSerial.size())
				drawn.blockSerial[block.offset] = a_staged.seq;
			if (!a_native || !block.drawnPrevious || std::size_t(at.previous) + block.rows > heldPalettes) {
				// A new skin in the block, or one whose previous half is sampled: its newest value from here. A recycled block can start
				// inside an older one's rows, so every entry it overlaps ends, and every still entry of another block's shape.
				EraseBlockBlends(block.offset, block.rows);
				EraseMovingBlocks(block.offset, block.rows, true);
				continue;
			}
			auto& out = drawn.palettes.Mutable();
			std::copy_n(previousRows.begin() + static_cast<std::ptrdiff_t>(read), block.rows, out.begin() + at.previous);
			read += block.rows;
			drawn.palettes.MarkRange(at.previous, block.rows);
			bool blending = false;
			if (blends(block.clock))
				blending = PushBlend(blockBlends, block.offset, block.clock, block.rows * 4, block.rows / 3, out[at.current].v, out[at.previous].v, a_staged.times);
			if (blending)
				blockBlends[block.offset].pivots = block.pivots;
			else if (!blockBlends.empty())
				blockBlends.erase(block.offset);
			if (!blending && std::memcmp(&out[at.current], &out[at.previous], std::size_t(block.rows) * sizeof(PaletteRow)) != 0)
				drawn.movingBlocks.emplace_back(block.offset, block.rows);
		}

		// The class blocks' copies, the newest replacing the older. A recycled block can start inside an older one's rows.
		for (const auto& block : a_staged.held) {
			EraseHeld(block.offset, block.rows, true);
			if (!block.copy) {
				heldBlocks.erase(block.offset);
				continue;
			}
			auto& entry = heldBlocks[block.offset];
			if (entry.rows != block.rows || entry.paletteClass != block.paletteClass)
				entry.expanded = nullptr;
			entry.rows = block.rows;
			entry.paletteClass = block.paletteClass;
			entry.firstPerson = block.firstPerson;
			entry.copy = block.copy;
		}

		CopyRuns(drawn.shading, a_staged.shadingRuns, a_staged.shadingData);
		for (const auto& [key, resources] : a_staged.fieldOwners) {
			if (resources)
				fieldOwners[key] = resources;
			else
				fieldOwners.erase(key);
		}
		drawn.applied = a_staged.seq;
	}

	void FrameValues::Impl::EraseBlockBlends(std::uint32_t a_offset, std::uint32_t a_rows)
	{
		if (blockBlends.empty())
			return;
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		for (auto it = blockBlends.begin(); it != blockBlends.end();) {
			const std::uint64_t entryEnd = std::uint64_t(it->first) + it->second.width / 4;
			if (it->first < end && a_offset < entryEnd)
				it = blockBlends.erase(it);
			else
				++it;
		}
	}

	void FrameValues::Impl::EraseMovingBlocks(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame)
	{
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		const auto stale = [&](const std::pair<std::uint32_t, std::uint32_t>& a_entry) {
			if (a_keepSame && a_entry.first == a_offset && a_entry.second == a_rows)
				return false;
			return a_entry.first < end && a_offset < std::uint64_t(a_entry.first) + a_entry.second;
		};
		const auto erased = std::erase_if(drawn.movingBlocks, stale) + std::erase_if(drawn.drawnMovingBlocks, stale);
		if (erased)
			staleBlocks.fetch_add(erased, std::memory_order_relaxed);
	}

	void FrameValues::Impl::EraseHeld(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame)
	{
		if (heldBlocks.empty())
			return;
		const std::uint64_t end = std::uint64_t(a_offset) + a_rows;
		// Blocks are disjoint, so only the one before a_offset can reach into the range from below.
		auto it = heldBlocks.lower_bound(a_offset);
		if (it != heldBlocks.begin()) {
			const auto before = std::prev(it);
			if (std::uint64_t(before->first) + before->second.rows > a_offset)
				it = before;
		}
		while (it != heldBlocks.end() && it->first < end) {
			if (a_keepSame && it->first == a_offset && it->second.rows == a_rows)
				++it;
			else
				it = heldBlocks.erase(it);
		}
	}

	void FrameValues::Impl::DedupeMoving()
	{
		std::ranges::sort(drawn.moving);
		drawn.moving.erase(std::unique(drawn.moving.begin(), drawn.moving.end()), drawn.moving.end());
		std::ranges::sort(drawn.movingBlocks);
		drawn.movingBlocks.erase(std::unique(drawn.movingBlocks.begin(), drawn.movingBlocks.end()), drawn.movingBlocks.end());
	}

	// Native, once per render: what the last render drew moving and no ticket applied since is drawn still now, so a repeated snapshot
	// draws without motion. What the tickets applied since wrote moving is what this render draws.
	void FrameValues::Impl::DrawStill()
	{
		if (!Snapshot::FrameCamera::Owned())
			return;
		std::vector<BindlessPlacement>* out = nullptr;
		for (const auto slot : drawn.drawnMoving) {
			if (slot >= drawn.rowSerial.size() || drawn.rowSerial[slot] > drawn.uploaded || slot >= drawn.rows.Size())
				continue;
			const auto& held = drawn.rows.Get()[slot];
			if (std::memcmp(held.world, held.previousWorld, sizeof(held.world)) == 0)
				continue;
			if (!out)
				out = &drawn.rows.Mutable();
			std::memcpy((*out)[slot].previousWorld, (*out)[slot].world, sizeof(BindlessPlacement::world));
			drawn.rows.Mark(slot);
			++stillRows;
		}
		std::vector<PaletteRow>* paletteOut = nullptr;
		for (const auto& [offset, count] : drawn.drawnMovingBlocks) {
			const auto at = PaletteRowsOf(offset, count);
			if (offset >= drawn.blockSerial.size() || drawn.blockSerial[offset] > drawn.uploaded || std::size_t(at.previous) + count > drawn.palettes.Size())
				continue;
			const std::size_t blockBytes = std::size_t(count) * sizeof(PaletteRow);
			const auto& held = drawn.palettes.Get();
			if (std::memcmp(&held[at.current], &held[at.previous], blockBytes) == 0)
				continue;
			if (!paletteOut)
				paletteOut = &drawn.palettes.Mutable();
			std::memcpy(&(*paletteOut)[at.previous], &(*paletteOut)[at.current], blockBytes);
			drawn.palettes.MarkRange(at.previous, count);
			++stillBlocks;
		}
		drawn.drawnMoving.swap(drawn.moving);
		drawn.moving.clear();
		drawn.drawnMovingBlocks.swap(drawn.movingBlocks);
		drawn.movingBlocks.clear();
		drawn.uploaded = drawn.applied;
	}

	namespace
	{
		// A step between two consecutive samples of one row or block longer than this (a teleport, a SetPosition) draws the newest
		// sample unblended. Rotation never breaks: the parts of one body turn by different amounts in one update (a robe's skirt bones
		// swing past 75 degrees in one update at high speed), and a break in one skin would draw it a sample ahead of the skins beside it. A change of
		// scale is no break either: a plugin that hides a bone shrinks it to almost nothing and back.
		constexpr float kBlendJump = 1024.0f;
		// Above this change of a unit rotation's element (about 75 degrees) an element-wise blend bends the part visibly, so the
		// rotation is slerped instead.
		constexpr float kSlerpTurn = 1.2f;

		/** @brief The unit quaternion (x, y, z, w) of a rotation matrix (row-major, rows of unit length). */
		void QuaternionOf(const float (&a_m)[9], float (&a_q)[4])
		{
			const float trace = a_m[0] + a_m[4] + a_m[8];
			if (trace > 0.0f) {
				const float s = std::sqrt(trace + 1.0f) * 2.0f;
				a_q[3] = 0.25f * s;
				a_q[0] = (a_m[7] - a_m[5]) / s;
				a_q[1] = (a_m[2] - a_m[6]) / s;
				a_q[2] = (a_m[3] - a_m[1]) / s;
			} else if (a_m[0] > a_m[4] && a_m[0] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[0] - a_m[4] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[7] - a_m[5]) / s;
				a_q[0] = 0.25f * s;
				a_q[1] = (a_m[1] + a_m[3]) / s;
				a_q[2] = (a_m[2] + a_m[6]) / s;
			} else if (a_m[4] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[4] - a_m[0] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[2] - a_m[6]) / s;
				a_q[0] = (a_m[1] + a_m[3]) / s;
				a_q[1] = 0.25f * s;
				a_q[2] = (a_m[5] + a_m[7]) / s;
			} else {
				const float s = std::sqrt(1.0f + a_m[8] - a_m[0] - a_m[4]) * 2.0f;
				a_q[3] = (a_m[3] - a_m[1]) / s;
				a_q[0] = (a_m[2] + a_m[6]) / s;
				a_q[1] = (a_m[5] + a_m[7]) / s;
				a_q[2] = 0.25f * s;
			}
		}

		/** @brief The rotation matrix (row-major) of a unit quaternion (x, y, z, w). */
		void RotationOf(const float (&a_q)[4], float (&a_m)[9])
		{
			const float x = a_q[0], y = a_q[1], z = a_q[2], w = a_q[3];
			a_m[0] = 1.0f - 2.0f * (y * y + z * z);
			a_m[1] = 2.0f * (x * y - z * w);
			a_m[2] = 2.0f * (x * z + y * w);
			a_m[3] = 2.0f * (x * y + z * w);
			a_m[4] = 1.0f - 2.0f * (x * x + z * z);
			a_m[5] = 2.0f * (y * z - x * w);
			a_m[6] = 2.0f * (x * z - y * w);
			a_m[7] = 2.0f * (y * z + x * w);
			a_m[8] = 1.0f - 2.0f * (x * x + y * y);
		}

		/**
		 * @brief Lerps two 3x4 matrices (row-major, translation in w) element-wise, then gives each rotation row the lerp of the two rows'
		 * lengths, so a turn between the samples does not shrink the part (a 60-degree step would shrink it by an eighth at the middle).
		 * A turn past kSlerpTurn slerps the rotation instead.
		 *
		 * With a_pivot (a point in the matrices' own space) the turn and the scale are about it: its image moves on the line between
		 * its two images. A palette row's pivot is its bone's origin in skin space, so the bone's world translation lerps and only
		 * vertices near the bone feel the row's turn. About the skin's origin instead, a finger a metre from it swings off its path
		 * and stretches, and two skins sharing a bone put it in different places.
		 */
		void LerpMatrix(const float* a_a, const float* a_b, float a_alpha, float* a_out, const float* a_pivot = nullptr)
		{
			// The pivot's images, lerped; the translation is set from them once the 3x3 part is known.
			float at[3];
			for (int row = 0; row < 3; ++row) {
				const float* ra = a_a + row * 4;
				const float* rb = a_b + row * 4;
				if (a_pivot) {
					const float pa = ra[0] * a_pivot[0] + ra[1] * a_pivot[1] + ra[2] * a_pivot[2] + ra[3];
					const float pb = rb[0] * a_pivot[0] + rb[1] * a_pivot[1] + rb[2] * a_pivot[2] + rb[3];
					at[row] = pa + (pb - pa) * a_alpha;
				} else
					at[row] = ra[3] + (rb[3] - ra[3]) * a_alpha;
			}
			const auto place = [&] {
				for (int row = 0; row < 3; ++row) {
					float* r = a_out + row * 4;
					r[3] = a_pivot ? at[row] - (r[0] * a_pivot[0] + r[1] * a_pivot[1] + r[2] * a_pivot[2]) : at[row];
				}
			};
			float la[3], lb[3], ua[9], ub[9];
			float turn = 0.0f;
			bool unit = true;
			for (int row = 0; row < 3; ++row) {
				const float* ra = a_a + row * 4;
				const float* rb = a_b + row * 4;
				la[row] = std::sqrt(ra[0] * ra[0] + ra[1] * ra[1] + ra[2] * ra[2]);
				lb[row] = std::sqrt(rb[0] * rb[0] + rb[1] * rb[1] + rb[2] * rb[2]);
				if (la[row] <= 1e-6f || lb[row] <= 1e-6f) {
					unit = false;
					continue;
				}
				for (int k = 0; k < 3; ++k) {
					ua[row * 3 + k] = ra[k] / la[row];
					ub[row * 3 + k] = rb[k] / lb[row];
					turn = (std::max)(turn, std::abs(ub[row * 3 + k] - ua[row * 3 + k]));
				}
			}
			const auto det = [](const float (&m)[9]) {
				return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
			};
			// A matrix scaled to nothing or mirrored has no rotation to slerp.
			if (unit && turn > kSlerpTurn && det(ua) > 0.0f && det(ub) > 0.0f) {
				float qa[4], qb[4], q[4], rotation[9];
				QuaternionOf(ua, qa);
				QuaternionOf(ub, qb);
				float cosine = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
				if (cosine < 0.0f) {
					cosine = -cosine;
					for (auto& v : qb)
						v = -v;
				}
				float wa = 1.0f - a_alpha, wb = a_alpha;
				if (cosine < 0.9995f) {
					const float angle = std::acos((std::min)(cosine, 1.0f));
					const float sine = std::sin(angle);
					wa = std::sin((1.0f - a_alpha) * angle) / sine;
					wb = std::sin(a_alpha * angle) / sine;
				}
				float length = 0.0f;
				for (int k = 0; k < 4; ++k) {
					q[k] = wa * qa[k] + wb * qb[k];
					length += q[k] * q[k];
				}
				length = std::sqrt(length);
				for (auto& v : q)
					v /= length;
				RotationOf(q, rotation);
				for (int row = 0; row < 3; ++row) {
					const float l = la[row] + (lb[row] - la[row]) * a_alpha;
					for (int k = 0; k < 3; ++k)
						a_out[row * 4 + k] = rotation[row * 3 + k] * l;
				}
				place();
				return;
			}
			for (int k = 0; k < 12; ++k)
				a_out[k] = a_a[k] + (a_b[k] - a_a[k]) * a_alpha;
			for (int row = 0; row < 3; ++row) {
				float* r = a_out + row * 4;
				const float l = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
				if (l > 1e-6f) {
					const float scale = (la[row] + (lb[row] - la[row]) * a_alpha) / l;
					r[0] *= scale;
					r[1] *= scale;
					r[2] *= scale;
				}
			}
			place();
		}

		/** @brief a_m (3x4, row-major, translation in w) into the camera's space: R^T (m - e). */
		void ToCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_m, float* a_out)
		{
			const float t[3]{ a_m[3] - a_e[0], a_m[7] - a_e[1], a_m[11] - a_e[2] };
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j)
					a_out[i * 4 + j] = a_r[0 * 3 + i] * a_m[0 * 4 + j] + a_r[1 * 3 + i] * a_m[1 * 4 + j] + a_r[2 * 3 + i] * a_m[2 * 4 + j];
				a_out[i * 4 + 3] = a_r[0 * 3 + i] * t[0] + a_r[1 * 3 + i] * t[1] + a_r[2 * 3 + i] * t[2];
			}
		}

		/** @brief The inverse of ToCamera: R m + e. */
		void FromCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_m, float* a_out)
		{
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j)
					a_out[i * 4 + j] = a_r[i * 3 + 0] * a_m[0 * 4 + j] + a_r[i * 3 + 1] * a_m[1 * 4 + j] + a_r[i * 3 + 2] * a_m[2 * 4 + j];
				a_out[i * 4 + 3] = a_r[i * 3 + 0] * a_m[3] + a_r[i * 3 + 1] * a_m[7] + a_r[i * 3 + 2] * a_m[11] + a_e[i];
			}
		}

		/** @brief A point into the camera's space and back. */
		void PointToCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_p, float* a_out)
		{
			const float t[3]{ a_p[0] - a_e[0], a_p[1] - a_e[1], a_p[2] - a_e[2] };
			for (int i = 0; i < 3; ++i)
				a_out[i] = a_r[0 * 3 + i] * t[0] + a_r[1 * 3 + i] * t[1] + a_r[2 * 3 + i] * t[2];
		}
		void PointFromCamera(const float (&a_r)[9], const float (&a_e)[3], const float* a_p, float* a_out)
		{
			for (int i = 0; i < 3; ++i)
				a_out[i] = a_r[i * 3 + 0] * a_p[0] + a_r[i * 3 + 1] * a_p[1] + a_r[i * 3 + 2] * a_p[2] + a_e[i];
		}

		/** @brief A heading turn about a vertical axis: a_yaw radians (positive turns right, as a camera's heading) through a_pivot. */
		struct HeadingTurn
		{
			float c = 1.0f, s = 0.0f, px = 0.0f, py = 0.0f;

			HeadingTurn(float a_yaw, const RE::NiPoint3& a_pivot) :
				c(std::cos(a_yaw)), s(std::sin(a_yaw)), px(a_pivot.x), py(a_pivot.y) {}

			/** @brief Turns a 3x4 matrix (row-major, translation in w): its rotation and its translation about the pivot. */
			void Matrix(float* a_m) const
			{
				a_m[3] -= px;
				a_m[7] -= py;
				for (int k = 0; k < 4; ++k) {
					const float x = a_m[k], y = a_m[4 + k];
					a_m[k] = c * x + s * y;
					a_m[4 + k] = c * y - s * x;
				}
				a_m[3] += px;
				a_m[7] += py;
			}

			/** @brief Turns a point about the pivot. */
			void Point(float* a_p) const
			{
				const float x = a_p[0] - px, y = a_p[1] - py;
				a_p[0] = c * x + s * y + px;
				a_p[1] = c * y - s * x + py;
			}
		};

		/** @brief Whether two 3x4 matrices are too far apart to blend: a translation jump. */
		bool Discontinuous(const float* a_a, const float* a_b)
		{
			const float dx = a_b[3] - a_a[3], dy = a_b[7] - a_a[7], dz = a_b[11] - a_a[11];
			return dx * dx + dy * dy + dz * dz > kBlendJump * kBlendJump;
		}
	}

	bool FrameValues::Impl::PushBlend(ankerl::unordered_dense::map<std::uint32_t, Blend>& a_map, std::uint32_t a_key, std::uint8_t a_clock,
		std::uint32_t a_width, std::uint32_t a_worlds, const float* a_value, const float* a_drawn, const SampleTimes& a_times)
	{
		const std::size_t clock = (a_clock & kClockMask) - 1;
		const double time = a_times.clock[clock];
		const bool firstPerson = a_clock & kFirstPersonRow;
		const bool row = a_width == kRowBlendWidth;
		const std::uint32_t matrices = row ? 1 : a_width / 12;
		auto [it, made] = a_map.try_emplace(a_key);
		auto& entry = it->second;
		if (!made && (entry.width != a_width || entry.clock != a_clock)) {
			// A different size or clock in the place: start again from what was drawn.
			made = true;
			entry = {};
		}
		const std::size_t valueBytes = std::size_t(a_width) * sizeof(float);
		if (made) {
			entry.clock = a_clock;
			entry.width = a_width;
			entry.worlds = a_worlds;
			entry.values.assign(std::size_t(a_width) * 4, 0.0f);
			std::memcpy(entry.Drawn(), a_drawn, valueBytes);
			// The drawn value held until the clock's previous sample: the motion starts there.
			if (const double before = appliedBefore[clock]; before > 0.0 && before < time) {
				std::memcpy(entry.Sample(0), a_drawn, valueBytes);
				entry.time[0] = before;
				entry.camera[0] = appliedCameraBefore;
				entry.count = 1;
			}
			++blendMade;
		}
		const auto camera = a_times.camera;
		if (entry.count && time <= entry.time[entry.count - 1]) {
			// The same source time again (a later pass republished it): the newer value replaces it.
			std::memcpy(entry.Sample(entry.count - 1), a_value, valueBytes);
			entry.camera[entry.count - 1] = camera;
			return true;
		}
		if (entry.count) {
			// A step too large to blend starts the entry again from this sample. First-person members compare in their anchor's
			// space, so a fast turn of the view is not a break.
			const float* last = entry.Sample(entry.count - 1);
			bool jump = false;
			float a[12], b[12];
			for (std::uint32_t m = 0; m < matrices && !jump; ++m) {
				const float* ma = last + m * 12;
				const float* mb = a_value + m * 12;
				if (firstPerson && m < a_worlds) {
					ToCamera(entry.camera[entry.count - 1].r, entry.camera[entry.count - 1].e, ma, a);
					ToCamera(camera.r, camera.e, mb, b);
					ma = a;
					mb = b;
				}
				jump = Discontinuous(ma, mb);
			}
			// A row hidden or shown (the third-person body's bound radius) is a break too.
			if (row && (last[15] == kHiddenBoundRadius) != (a_value[15] == kHiddenBoundRadius))
				jump = true;
			if (jump) {
				entry.count = 0;
				++blendBreaks;
			}
		}
		// A value held since its last sample holds until the clock's previous time, then moves to the new one.
		if (const double before = appliedBefore[clock]; entry.count && before > entry.time[entry.count - 1] && before < time) {
			if (entry.count == 3) {
				std::memmove(entry.Sample(0), entry.Sample(1), 2 * valueBytes);
				entry.time = { entry.time[1], entry.time[2], 0.0 };
				entry.camera = { entry.camera[1], entry.camera[2], BlendCamera{} };
				entry.count = 2;
			}
			std::memcpy(entry.Sample(entry.count), entry.Sample(entry.count - 1), valueBytes);
			entry.time[entry.count] = before;
			entry.camera[entry.count] = entry.camera[entry.count - 1];
			++entry.count;
		}
		if (entry.count == 3) {
			std::memmove(entry.Sample(0), entry.Sample(1), 2 * valueBytes);
			entry.time = { entry.time[1], entry.time[2], 0.0 };
			entry.camera = { entry.camera[1], entry.camera[2], BlendCamera{} };
			entry.count = 2;
		}
		if (firstPerson && row && a_worlds) {
			float local[12];
			ToCamera(camera.r, camera.e, a_value, local);
			Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Sample, a_key, { local[3], local[7], local[11] });
		}
		std::memcpy(entry.Sample(entry.count), a_value, valueBytes);
		entry.time[entry.count] = time;
		entry.camera[entry.count] = camera;
		++entry.count;
		return true;
	}

	void FrameValues::Impl::ExpandHeld(const Job& a_job, bool a_repeat)
	{
		if (heldBlocks.empty())
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.ExpandHeld");
		const auto start = std::chrono::steady_clock::now();
		const auto& camera = a_job.drawnCamera;
		const bool sameCamera = camera.valid == heldCamera.valid && std::memcmp(camera.rotation, heldCamera.rotation, sizeof(camera.rotation)) == 0 &&
		                        std::memcmp(camera.eye, heldCamera.eye, sizeof(camera.eye)) == 0;
		heldCamera = camera;
		std::vector<PaletteRow>* out = nullptr;
		std::uint64_t blocks = 0, rowCount = 0, skipped = 0;
		for (std::uint8_t c = 0; c < Api::kPaletteRowsClasses; ++c) {
			const auto* entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1));
			if (!entry || !entry->contribution.expand)
				continue;
			heldWrites.clear();
			heldOffsets.clear();
			for (auto& [offset, held] : heldBlocks) {
				if (held.paletteClass != c)
					continue;
				const auto at = PaletteRowsOf(offset, held.rows);
				if (std::size_t(at.current) + held.rows > drawn.palettes.Size())
					continue;
				// A frozen system seen from where it was last expanded draws the rows it has.
				if (sameCamera && held.expanded == held.copy) {
					++skipped;
					continue;
				}
				if (!out)
					out = &drawn.palettes.Mutable();
				// Until its first expansion the block's drawn rows hold what was there before: all of them are written.
				heldWrites.push_back({ held.copy.get(), held.firstPerson, held.rows, (*out)[at.current].v, held.expanded ? std::min(held.liveRows, held.rows) : held.rows });
				heldOffsets.push_back(offset);
			}
			if (heldWrites.empty())
				continue;
			// Blocks are independent. Past a few dozen they spread over DCLF's pool, as the sampling job's chunks do.
			const auto expand = entry->contribution.expand;
			const auto* globals = a_job.globals.get();
			if (heldWrites.size() <= kExpandGrain)
				expand({ camera, globals, heldWrites });
			else
				::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.ExpandHeld", heldWrites.size(), kExpandGrain,
					[&](std::size_t a_begin, std::size_t a_end) { expand({ camera, globals, std::span(heldWrites).subspan(a_begin, a_end - a_begin) }); });
			for (std::size_t w = 0; w < heldWrites.size(); ++w) {
				auto& held = heldBlocks[heldOffsets[w]];
				const std::uint32_t before = held.expanded ? std::min(held.liveRows, held.rows) : held.rows;
				const std::uint32_t written = std::min(std::max(before, heldWrites[w].liveRows), held.rows);
				held.expanded = held.copy;
				held.liveRows = heldWrites[w].liveRows;
				if (written)
					drawn.palettes.MarkRange(PaletteRowsOf(heldOffsets[w], held.rows).current, written);
				rowCount += written;
			}
			blocks += heldWrites.size();
		}
		heldExpanded += blocks;
		heldExpandedRows += rowCount;
		heldSkipped += skipped;
		if (a_repeat)
			heldRepeats += blocks;
		heldUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
	}

	// Native, once per upload, after DrawStill: every blend entry draws its pair around the render's presentation time. The
	// previous value is what the last upload drew. A render draws its ticket's row set, with values blended to presentation time.
	void FrameValues::Impl::CapturePoses(const Job& a_job)
	{
		const auto blocks = PoseCapture::Blocks();
		PoseCapture::BeginRender(a_job.seq);
		const auto& frame = a_job.present;
		const bool bodyTurns = a_job.bodyTurn.valid && a_job.bodyTurn.yaw != 0.0f;
		std::vector<float> expected;
		for (const auto& block : blocks) {
			const auto at = PaletteRowsOf(block.offset, block.rows);
			if (std::size_t(at.previous) + block.rows > drawn.palettes.Size() || std::size_t(at.current) + block.rows > drawn.palettes.Size())
				continue;
			const std::size_t floats = std::size_t(block.rows) * 4;
			PoseCapture::RenderBlock out;
			out.offset = block.offset;
			out.skin = block.skin;
			if (PoseCapture::FaultPalette(block.skin, floats, expected)) {
				std::memcpy(drawn.palettes.Mutable()[at.current].v, expected.data(), floats * sizeof(float));
				drawn.palettes.MarkRange(at.current, block.rows);
				out.flags |= PoseCapture::RenderBlock::kFault;
			}
			const float* uploaded = drawn.palettes.Get()[at.current].v;
			// The blend entry after BlendDrawn holds the pair this render drew between, oldest first (Snapshot::PairStart).
			if (const auto it = blockBlends.find(block.offset); it != blockBlends.end() && it->second.count && it->second.width == floats) {
				const auto& entry = it->second;
				out.flags |= PoseCapture::RenderBlock::kBlending;
				if (entry.clock & kFirstPersonRow)
					out.flags |= PoseCapture::RenderBlock::kFirstPerson;
				if (bodyTurns && (entry.clock & kPlayerBody))
					out.flags |= PoseCapture::RenderBlock::kTurned;
				out.count = entry.count;
				const std::size_t pair = std::min<std::size_t>(entry.count, 2);
				for (std::size_t i = 0; i < pair; ++i) {
					out.time[i] = entry.time[i];
					out.sample[i] = PoseCapture::Hash(entry.Sample(i), floats * sizeof(float));
				}
				if (std::memcmp(uploaded, entry.Sample(entry.count - 1), floats * sizeof(float)) == 0)
					out.flags |= PoseCapture::RenderBlock::kMatchesNewest;
				if (entry.count >= 2 && frame.active) {
					const std::size_t clock = (entry.clock & kClockMask) - 1;
					out.alpha = frame.Alpha(static_cast<Snapshot::PresentationClock::Clock>(clock), entry.time[0], entry.time[1]);
					expected.resize(floats);
					const auto* pivots = entry.pivots && entry.pivots->size() * 12 == floats ? entry.pivots->data() : nullptr;
					if (pivots)
						out.flags |= PoseCapture::RenderBlock::kPivots;
					for (std::size_t m = 0; m < floats / 12; ++m)
						LerpMatrix(entry.Sample(0) + m * 12, entry.Sample(1) + m * 12, out.alpha, expected.data() + m * 12, pivots ? pivots[m].data() : nullptr);
					if (std::memcmp(uploaded, expected.data(), floats * sizeof(float)) == 0)
						out.flags |= PoseCapture::RenderBlock::kMatchesLerp;
				}
			}
			PoseCapture::OnRenderBlock(out, std::span<const float>(uploaded, floats));
		}
		PoseCapture::EndRender();
	}

	void FrameValues::Impl::BlendDrawn(const Job& a_job)
	{
		const bool wantNewest = newestWanted.load(std::memory_order_relaxed);
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Rows, rowBlends.size());
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Palettes, blockBlends.size());
		if (rowBlends.empty() && blockBlends.empty() && turnBlends.empty())
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Blend");
		const auto start = std::chrono::steady_clock::now();
		const auto& frame = a_job.present;
		if (probedAt) {
			probed.blendRows = static_cast<std::uint32_t>(rowBlends.size() + turnBlends.size());
			probed.blendBlocks = static_cast<std::uint32_t>(blockBlends.size());
			for (const auto& [offset, entry] : blockBlends)
				probed.blendPaletteRows += entry.width / 4;
		}
		// First-person members are placed at the render's first-person anchor, which its first-person view draws from.
		const BlendCamera& place = a_job.havePlace ? a_job.place : appliedCamera;
		// A reset (a cut, a teleport, a load, a pause): every entry draws its newest sample and leaves, except a first-person member's.
		const bool reset = frame.epoch != std::exchange(blendEpoch, frame.epoch);
		std::shared_ptr<Newest> made = wantNewest ? std::make_shared<Newest>() : nullptr;
		auto& current = blendScratch;
		// The player's body turns with the drawn camera's stepped look input (FrameCamera::PlayerBodyTurn).
		const bool bodyTurns = a_job.bodyTurn.valid && a_job.bodyTurn.yaw != 0.0f;
		const HeadingTurn bodyTurn(bodyTurns ? a_job.bodyTurn.yaw : 0.0f, a_job.bodyTurn.pivot);
		// a_entry's value in current, turned when it is the player's body. True when it turned.
		const auto turnBody = [&](const Blend& a_entry) {
			if (!bodyTurns || !(a_entry.clock & kPlayerBody))
				return false;
			const bool row = a_entry.width == kRowBlendWidth;
			for (std::size_t m = 0; m < a_entry.worlds; ++m)
				bodyTurn.Matrix(current.data() + m * 12);
			for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4)
				bodyTurn.Point(current.data() + sphere);
			return true;
		};
		// a_entry's value now into current. True when it is the newest sample.
		const auto evaluate = [&](Blend& a_entry) {
			const std::size_t width = a_entry.width;
			current.resize(width);
			const std::size_t clock = (a_entry.clock & kClockMask) - 1;
			if (reset && a_entry.count > 1) {
				std::memmove(a_entry.Sample(0), a_entry.Sample(a_entry.count - 1), width * sizeof(float));
				a_entry.time[0] = a_entry.time[a_entry.count - 1];
				a_entry.camera[0] = a_entry.camera[a_entry.count - 1];
				a_entry.count = 1;
			}
			const bool firstPerson = a_entry.clock & kFirstPersonRow;
			const bool row = width == kRowBlendWidth;
			const std::size_t matrices = row ? 1 : width / 12;
			const auto takeNewest = [&] {
				const float* newestValue = a_entry.Sample(a_entry.count - 1);
				std::memcpy(current.data(), newestValue, width * sizeof(float));
				if (firstPerson) {
					// Its place in its sample's camera space, put at the drawn camera.
					const auto& c = a_entry.camera[a_entry.count - 1];
					float local[12];
					for (std::size_t m = 0; m < a_entry.worlds; ++m) {
						ToCamera(c.r, c.e, newestValue + m * 12, local);
						FromCamera(place.r, place.e, local, current.data() + m * 12);
					}
					for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
						float p[3];
						PointToCamera(c.r, c.e, newestValue + sphere, p);
						PointFromCamera(place.r, place.e, p, current.data() + sphere);
					}
				}
				return true;
			};
			if (a_entry.count < 2 || !frame.active)
				return takeNewest();
			// The pair whose start is at or before the presentation time (Snapshot/Presented.h's rule). Older samples go.
			const double present = frame.present[clock];
			const std::size_t i = Snapshot::PairStart(a_entry.time.data(), a_entry.count, present);
			if (i) {
				const std::size_t keep = a_entry.count - i;
				std::memmove(a_entry.Sample(0), a_entry.Sample(i), keep * width * sizeof(float));
				for (std::size_t k = 0; k < keep; ++k) {
					a_entry.time[k] = a_entry.time[k + i];
					a_entry.camera[k] = a_entry.camera[k + i];
				}
				a_entry.count = static_cast<std::uint8_t>(keep);
			}
			const float alpha = frame.Alpha(static_cast<Snapshot::PresentationClock::Clock>(clock), a_entry.time[0], a_entry.time[1]);
			if (alpha >= 1.0f && a_entry.count == 2)
				return takeNewest();
			const float* a = a_entry.Sample(0);
			const float* b = a_entry.Sample(1);
			// A palette block's matrices turn about their bones (LerpMatrix); the pivots are in skin space, which the camera moves leave alone.
			const auto* pivots = a_entry.pivots && a_entry.pivots->size() == matrices ? a_entry.pivots->data() : nullptr;
			const auto pivot = [&](std::size_t a_m) { return pivots ? pivots[a_m].data() : nullptr; };
			if (firstPerson) {
				// place x lerp(eyeA^-1 MA, eyeB^-1 MB), each anchor a first-person eye with its camera's rotation and place the render's:
				// the members stay locked to the first-person view however the camera moved between the samples, and how far the eye
				// trailed the camera in each sample does not reach the screen.
				const auto& ca = a_entry.camera[0];
				const auto& cb = a_entry.camera[1];
				float la[12], lb[12], mixed[12];
				for (std::size_t m = a_entry.worlds; m < matrices; ++m)
					LerpMatrix(a + m * 12, b + m * 12, alpha, current.data() + m * 12, pivot(m));
				for (std::size_t m = 0; m < a_entry.worlds; ++m) {
					ToCamera(ca.r, ca.e, a + m * 12, la);
					ToCamera(cb.r, cb.e, b + m * 12, lb);
					LerpMatrix(la, lb, alpha, mixed, pivot(m));
					FromCamera(place.r, place.e, mixed, current.data() + m * 12);
				}
				// The bound and the sun entry: centres in the camera's space, the larger radius.
				for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
					float pa[3], pb[3], p[3];
					PointToCamera(ca.r, ca.e, a + sphere, pa);
					PointToCamera(cb.r, cb.e, b + sphere, pb);
					for (int k = 0; k < 3; ++k)
						p[k] = pa[k] + (pb[k] - pa[k]) * alpha;
					PointFromCamera(place.r, place.e, p, current.data() + sphere);
					current[sphere + 3] = (std::max)(a[sphere + 3], b[sphere + 3]);
				}
			} else {
				// Element-wise per matrix: records are final matrices with no hierarchy, and a step's rotation is moderate (larger ones
				// broke above).
				for (std::size_t m = 0; m < matrices; ++m)
					LerpMatrix(a + m * 12, b + m * 12, alpha, current.data() + m * 12, pivot(m));
				// The bound and the sun entry (the cascades' caster test): lerped centres, the larger radius.
				for (std::size_t sphere = 12; row && sphere < kRowBlendWidth; sphere += 4) {
					for (std::size_t k = sphere; k < sphere + 3; ++k)
						current[k] = a[k] + (b[k] - a[k]) * alpha;
					current[sphere + 3] = (std::max)(a[sphere + 3], b[sphere + 3]);
				}
			}
			// Hidden bounds are never lerped: a hidden row keeps the newest bound.
			if (row && (a[15] == kHiddenBoundRadius || b[15] == kHiddenBoundRadius))
				std::memcpy(current.data() + 12, a_entry.Sample(a_entry.count - 1) + 12, 4 * sizeof(float));
			return false;
		};

		auto& erase = blendErase;
		erase.clear();
		std::vector<BindlessPlacement>* rowsOut = nullptr;
		const std::size_t slots = drawn.rows.Size();
		for (auto& [slot, entry] : rowBlends) {
			if (slot >= slots || entry.count == 0) {
				erase.push_back(slot);
				continue;
			}
			const bool atNewest = evaluate(entry);
			// A turned body is never still: it leaves the blend once the turn ends.
			const bool turned = turnBody(entry);
			if (entry.clock & kFirstPersonRow) {
				float local[12];
				ToCamera(place.r, place.e, current.data(), local);
				Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Member, slot, { local[3], local[7], local[11] });
			}
			const bool still = atNewest && !turned && std::memcmp(entry.Drawn(), current.data(), 12 * sizeof(float)) == 0;
			BindlessPlacement row = drawn.rows.Get()[slot];
			std::memcpy(row.world, current.data(), sizeof(row.world));
			std::memcpy(row.bound, current.data() + 12, sizeof(row.bound));
			std::memcpy(row.sunEntry, current.data() + 16, sizeof(row.sunEntry));
			std::memcpy(row.previousWorld, entry.Drawn(), sizeof(row.previousWorld));
			if (std::memcmp(&row, &drawn.rows.Get()[slot], sizeof(row)) != 0) {
				if (!rowsOut)
					rowsOut = &drawn.rows.Mutable();
				(*rowsOut)[slot] = row;
				drawn.rows.Mark(slot);
			}
			std::memcpy(entry.Drawn(), current.data(), kRowBlendWidth * sizeof(float));
			if (made)
				std::memcpy(made->worlds[slot].data(), entry.Sample(entry.count - 1), 12 * sizeof(float));
			// Drawn twice at the newest sample: the row is still and leaves the blend. A first-person member stays: the drawn camera
			// places it every render.
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(slot);
		}
		blendRows += rowBlends.size();
		for (const auto slot : erase)
			rowBlends.erase(slot);

		erase.clear();
		std::vector<PaletteRow>* palettesOut = nullptr;
		for (auto& [offset, entry] : blockBlends) {
			const std::uint32_t blockRows = entry.width / 4;
			const auto at = PaletteRowsOf(offset, blockRows);
			if (entry.count == 0 || std::size_t(at.previous) + blockRows > drawn.palettes.Size()) {
				erase.push_back(offset);
				continue;
			}
			const bool atNewest = evaluate(entry);
			const bool turned = turnBody(entry);
			const std::size_t valueBytes = std::size_t(entry.width) * sizeof(float);
			const bool still = atNewest && !turned && std::memcmp(entry.Drawn(), current.data(), valueBytes) == 0;
			const auto& held = drawn.palettes.Get();
			if (std::memcmp(held[at.current].v, current.data(), valueBytes) != 0 || std::memcmp(held[at.previous].v, entry.Drawn(), valueBytes) != 0) {
				if (!palettesOut)
					palettesOut = &drawn.palettes.Mutable();
				std::memcpy((*palettesOut)[at.current].v, current.data(), valueBytes);
				std::memcpy((*palettesOut)[at.previous].v, entry.Drawn(), valueBytes);
				drawn.palettes.MarkRange(at.current, 2ull * blockRows);
			}
			std::memcpy(entry.Drawn(), current.data(), valueBytes);
			if (made) {
				auto& rowsMade = made->blocks[offset];
				rowsMade.resize(blockRows);
				std::memcpy(rowsMade.data(), entry.Sample(entry.count - 1), valueBytes);
			}
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(offset);
		}
		blendBlocks += blockBlends.size();
		for (const auto offset : erase)
			blockBlends.erase(offset);
		// A turn's matrices: the value stays in the entry, where TurnDrawn takes it.
		erase.clear();
		for (auto& [slot, entry] : turnBlends) {
			const bool atNewest = evaluate(entry);
			const bool turnsBody = turnBody(entry);
			const std::size_t valueBytes = std::size_t(entry.width) * sizeof(float);
			const bool still = atNewest && !turnsBody && std::memcmp(entry.Drawn(), current.data(), valueBytes) == 0;
			std::memcpy(entry.Drawn(), current.data(), valueBytes);
			if (still && !(entry.clock & kFirstPersonRow))
				erase.push_back(slot);
		}
		blendRows += turnBlends.size();
		for (const auto slot : erase)
			turnBlends.erase(slot);
		newest = std::move(made);
		blendUs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
	}

	void FrameValues::Impl::TurnDrawn(const Job& a_job)
	{
		// Without a drawn camera no world is drawn.
		if (turnedRows.empty() || !a_job.drawnCamera.valid)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Turn");
		const auto start = std::chrono::steady_clock::now();
		const auto& camera = a_job.drawnCamera;
		const bool sameCamera = turnCamera.valid && std::memcmp(camera.rotation, turnCamera.rotation, sizeof(camera.rotation)) == 0 &&
		                        std::memcmp(camera.eye, turnCamera.eye, sizeof(camera.eye)) == 0;
		turnCamera = camera;
		RE::NiMatrix3 rotation;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				rotation.entry[i][j] = camera.rotation[i * 3 + j];
		const auto viewer = PlacementRows::Viewer::Of(rotation, { camera.eye[0], camera.eye[1], camera.eye[2] });
		std::vector<BindlessPlacement>* out = nullptr;
		std::vector<PaletteRow>* palettesOut = nullptr;
		std::vector<PaletteRow> previousPalette;
		std::uint64_t computed = 0;
		for (auto& [slot, entry] : turnedRows) {
			if (slot >= drawn.rows.Size())
				continue;
			const auto blend = turnBlends.find(slot);
			BindlessPlacement row = drawn.rows.Get()[slot];
			if (entry.drawn)
				std::memcpy(row.previousWorld, entry.world, sizeof(row.previousWorld));
			previousPalette = entry.palette;
			if (!sameCamera || entry.changed || blend != turnBlends.end()) {
				entry.palette.resize(PlacementRows::TurnPaletteRows(*entry.turn));
				PlacementRows::TurnTo(*entry.turn, blend != turnBlends.end() ? blend->second.Drawn() : entry.turn->front().data(), viewer, entry.world, entry.bound,
					entry.palette.empty() ? nullptr : entry.palette.front().v);
				// The render after a blend ends still has its last value to replace.
				entry.changed = blend != turnBlends.end();
				++computed;
			}
			std::memcpy(row.world, entry.world, sizeof(row.world));
			if (!entry.drawn)
				std::memcpy(row.previousWorld, entry.world, sizeof(row.previousWorld));
			// The block's rows hold the sampled bones, whose worlds are the last cull's: both halves are written over, whatever wrote them.
			if (const auto count = static_cast<std::uint32_t>(entry.palette.size()); count && entry.block != kNoObjectSlot) {
				if (!entry.drawn || previousPalette.size() != count)
					previousPalette = entry.palette;
				const auto at = PaletteRowsOf(entry.block, count);
				const std::size_t blockBytes = count * sizeof(PaletteRow);
				const auto& held = drawn.palettes.Get();
				if (std::size_t(at.current) + count <= held.size() && std::size_t(at.previous) + count <= held.size() &&
					(std::memcmp(&held[at.current], entry.palette.data(), blockBytes) != 0 || std::memcmp(&held[at.previous], previousPalette.data(), blockBytes) != 0)) {
					if (!palettesOut)
						palettesOut = &drawn.palettes.Mutable();
					std::memcpy(&(*palettesOut)[at.current], entry.palette.data(), blockBytes);
					std::memcpy(&(*palettesOut)[at.previous], previousPalette.data(), blockBytes);
					drawn.palettes.MarkRange(at.current, count);
					drawn.palettes.MarkRange(at.previous, count);
				}
			}
			entry.drawn = true;
			if (row.bound[3] != kHiddenBoundRadius)
				std::memcpy(row.bound, entry.bound, sizeof(row.bound));
			if (std::memcmp(&row, &drawn.rows.Get()[slot], sizeof(row)) == 0)
				continue;
			if (!out)
				out = &drawn.rows.Mutable();
			(*out)[slot] = row;
			drawn.rows.Mark(slot);
		}
		turnRows += turnedRows.size();
		turnComputed += computed;
		const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		turnUs += us;
		for (auto max = turnMaxUs.load(std::memory_order_relaxed); us > max && !turnMaxUs.compare_exchange_weak(max, us, std::memory_order_relaxed);) {}
	}

	void FrameValues::Impl::BuildLateRows(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.LatePoses");
		const auto newestSample = [](const ankerl::unordered_dense::map<std::uint32_t, Blend>& a_blends, std::uint32_t a_key) -> const float* {
			const auto it = a_blends.find(a_key);
			return it != a_blends.end() && it->second.count ? it->second.Sample(it->second.count - 1) : nullptr;
		};
		// Only plain kept movers, not first-person members or palette rows class items.
		const auto find = [&](const void* a_geometry, LatePoses::Location& a_at) {
			const auto it = moverAt.find(a_geometry);
			if (it == moverAt.end())
				return false;
			const auto& mover = keptMovers[it->second];
			if (!mover.live || mover.item.firstPerson || mover.item.itemClass != Api::FrameValueItemClass::None)
				return false;
			a_at = { mover.item.slot, mover.item.layerSlot, mover.item.boneOffset, mover.item.boneRows, newestSample(rowBlends, mover.item.slot),
				newestSample(rowBlends, mover.item.layerSlot), newestSample(blockBlends, mover.item.boneOffset) };
			return true;
		};
		LatePoses::BuildRows(*a_job.latePlan, find, drawn.rows.Get(), drawn.palettes.Get(), lateRows);
	}

	void FrameValues::Impl::MarkLateDirty()
	{
		for (const auto& [first, count] : lateDirtyPlacements)
			drawn.rows.MarkRange(first, count);
		for (const auto& [first, count] : lateDirtyPalettes)
			drawn.palettes.MarkRange(first, count);
		lateDirtyPlacements.clear();
		lateDirtyPalettes.clear();
	}

	void FrameValues::Impl::HoldFields(const Job& a_job, std::vector<org::StreamingUploadRange>& a_overrides)
	{
		const std::uint64_t shadingUnits = a_job.targets[static_cast<std::size_t>(FrameValueBuffer::Shading)].units;
		for (auto it = heldFields.begin(); it != heldFields.end();) {
			auto& held = it->second;
			const std::size_t b = kFrameValueBuffers + held.pool;
			const std::uint64_t slot = it->first / Extensions::kShadingRowFields;
			if (b < a_job.targets.size() && held.row < a_job.targets[b].units) {
				// The version holds the row now, so the value goes out, again if an earlier upload sent the held bytes.
				if (held.sent && slot < drawn.shading.Size())
					drawn.shading.Mark(static_cast<std::size_t>(slot));
				it = heldFields.erase(it);
				continue;
			}
			++fieldsHeld;
			const auto& range = kShadingFieldRanges[it->first % Extensions::kShadingRowFields];
			if (slot < drawn.shading.Size() && slot < shadingUnits) {
				a_overrides.push_back({ held.previous.data(), range.bytes, static_cast<std::size_t>(slot) * sizeof(BindlessShading) + range.offset });
				held.sent = true;
			}
			++it;
		}
		std::ranges::sort(a_overrides, {}, &org::StreamingUploadRange::dstOffset);
	}

	void FrameValues::Impl::Upload(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Upload");
		GatherAll(a_job);
		EndStep(StallProbe::ValuesStep::Gather);
		if (WriteScatter(a_job))
			return;
		// The runs outgrew the table Kick sized. The kept arrays hold every row current, so each version sent whole is right too,
		// and it takes few runs. It always fits: no send passes its version, and the own region or the lent overflow holds the bound.
		if (wholeResends++ == 0)
			logger::warn("[DCLF] frame values {}: {} runs outgrew the scatter's table ({} entries); this upload sends every version whole", a_job.seq,
				scatterPieces.size(), a_job.layout.tableEntries);
		sendWhole = true;
		GatherAll(a_job);
		sendWhole = false;
		if (!WriteScatter(a_job))
			throw std::runtime_error(fmt::format("its whole versions ({} pieces) do not fit the staging Kick sized ({} table entries and {} bytes, overflow {} and {})",
				scatterPieces.size(), a_job.layout.tableEntries, a_job.layout.dataBytes, a_job.overflow ? a_job.overflowLayout.tableEntries : 0,
				a_job.overflow ? a_job.overflowLayout.dataBytes : 0));
	}

	void FrameValues::Impl::GatherAll(const Job& a_job)
	{
		scatterPieces.clear();
		gathered = 0;
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.placements");
			Gather(a_job, FrameValueBuffer::Placements, drawn.rows);
		}
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.palettes");
			Gather(a_job, FrameValueBuffer::Palettes, drawn.palettes);
		}
		// The next build marks the late rows changed, so the twins are sent the frame's rows there again. Overrides past the version wait.
		const auto inVersion = [&](FrameValueBuffer a_buffer, std::uint64_t a_endRow) { return a_endRow <= a_job.targets[static_cast<std::size_t>(a_buffer)].units; };
		if (a_job.latePlan) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.latePlacements");
			auto& overrides = overrideRanges;
			overrides.clear();
			for (std::size_t i = 0; i < lateRows.placements.size(); ++i) {
				const std::uint32_t slot = lateRows.placementSlots[i];
				lateDirtyPlacements.emplace_back(slot, 1u);
				if (inVersion(FrameValueBuffer::PlacementsLate, std::uint64_t(slot) + 1))
					overrides.push_back({ &lateRows.placements[i], sizeof(BindlessPlacement), std::size_t(slot) * sizeof(BindlessPlacement) });
			}
			std::ranges::sort(overrides, {}, &org::StreamingUploadRange::dstOffset);
			Gather(a_job, FrameValueBuffer::PlacementsLate, drawn.rows, overrides);
		}
		if (a_job.latePlan) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.latePalettes");
			auto& overrides = overrideRanges;
			overrides.clear();
			std::size_t at = 0;
			for (const auto& [first, count] : lateRows.paletteRuns) {
				lateDirtyPalettes.emplace_back(first, count);
				if (inVersion(FrameValueBuffer::PalettesLate, std::uint64_t(first) + count))
					overrides.push_back({ &lateRows.palettes[at], std::size_t(count) * sizeof(PaletteRow), std::size_t(first) * sizeof(PaletteRow) });
				at += count;
			}
			std::ranges::sort(overrides, {}, &org::StreamingUploadRange::dstOffset);
			Gather(a_job, FrameValueBuffer::PalettesLate, drawn.palettes, overrides);
		}
		{
			DCLF_ZONE("CS.DCLF.FrameValues.Send.shading");
			auto& overrides = overrideRanges;
			overrides.clear();
			HoldFields(a_job, overrides);
			auto owners = std::make_shared<ResourceOwners>();
			owners->reserve(fieldOwners.size());
			for (const auto& [key, owner] : fieldOwners)
				owners->push_back(owner);
			a_job.fieldResources->push_back(owners);
			Gather(a_job, FrameValueBuffer::Shading, drawn.shading, overrides);
			pendingOwners = std::move(owners);
		}
		// Tracy zone names are static, so the row set's name goes in the zone text.
		ForEachRegistered(a_job, Pools::All, [](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) {
			DCLF_ZONE("CS.DCLF.FrameValues.Send.Registered");
			ZoneText(a_entry.name.data(), a_entry.name.size());
			a_entry.send(a_producer);
		});
	}
}
