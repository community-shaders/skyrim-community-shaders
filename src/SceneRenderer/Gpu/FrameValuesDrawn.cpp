// The frame values' drawn rows: what each sampling job changed is staged in a ticket, and an upload applies the tickets up to its
// render's. The samples that blend stay in their tickets, where the blend reads them (FrameValuesBlend.cpp).

#include "SceneRenderer/Gpu/FrameValuesImpl.h"

namespace SceneRenderer
{
	namespace
	{
		/** @brief The runs a sampled array's running build changed, and their elements. */
		template <class T>
		void StageRuns(const KeptWholeArray<T>& a_rows, std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, Blend::PlainBuffer<T>& a_data)
		{
			// The build opened at its own content epoch (BeginSampledBuild), so the journal holds only this build's entries.
			const auto changes = a_rows.View().changes;
			const auto& elements = a_rows.Get();
			changes.ForEachRun(changes.floor, elements.size(), [&](std::uint64_t a_first, std::uint64_t a_count) {
				a_runs.emplace_back(static_cast<std::uint32_t>(a_first), static_cast<std::uint32_t>(a_count));
				const std::size_t at = a_data.Grow(a_count);
				std::memcpy(&a_data[at], elements.data() + a_first, a_count * sizeof(T));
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
		void CopyRuns(KeptWholeArray<T>& a_rows, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_runs, const Blend::PlainBuffer<T>& a_data)
		{
			if (a_runs.empty())
				return;
			auto& out = a_rows.Mutable();
			std::size_t at = 0;
			for (const auto& [first, count] : a_runs) {
				std::memcpy(out.data() + first, &a_data[at], count * sizeof(T));
				a_rows.MarkRange(first, count);
				at += count;
			}
		}

		void CopyRows(FrameValues::PaletteRow* a_to, const FrameValues::PaletteRow* a_from, std::uint32_t a_rows)
		{
			std::memcpy(a_to, a_from, std::size_t(a_rows) * sizeof(FrameValues::PaletteRow));
		}

		/** @brief A block's pivots as the kernels take them, or null. */
		const float* PivotsOf(const std::shared_ptr<const WriterPublish::BonePivots>& a_pivots) { return a_pivots ? a_pivots->front().data() : nullptr; }
	}

	void FrameValues::Impl::Staged::Clear()
	{
		seq = 0;
		times = {};
		rowCount = paletteCount = shadingCount = 0;
		rowRuns.clear();
		paletteRuns.clear();
		shadingRuns.clear();
		rows.Clear();
		rowModes.clear();
		rowClocks.clear();
		turns.clear();
		palettes.Clear();
		columns.Clear();
		shading.Clear();
		blocks.clear();
		held.clear();
		retired.clear();
		fieldOwners.clear();
	}

	FrameValues::Impl::Staged& FrameValues::Impl::TakeTicket()
	{
		if (spareTickets.empty()) {
			tickets.push_back(std::make_unique<Staged>());
			tickets.back()->spares = &spareTickets;
			spareTickets.push_back(tickets.back().get());
		}
		auto& ticket = *spareTickets.back();
		spareTickets.pop_back();
		ticket.Clear();
		ticket.open = true;
		return ticket;
	}

	void FrameValues::Impl::CloseTicket(Staged& a_ticket)
	{
		// Only its samples are read from here. The rest can hold resources.
		a_ticket.turns.clear();
		a_ticket.blocks.clear();
		a_ticket.held.clear();
		a_ticket.fieldOwners.clear();
		a_ticket.open = false;
		if (!a_ticket.uses)
			spareTickets.push_back(&a_ticket);
	}

	void FrameValues::Impl::FoldTickets()
	{
		if (tickets.size() - spareTickets.size() <= kMaxTickets)
			return;
		for (const auto& ticket : tickets)
			ticket->folding = !ticket->open;
		auto& into = TakeTicket();
		into.folding = false;
		const auto move = [&](InTicket& a_sample, auto&& a_copy) {
			if (!a_sample.ticket->folding)
				return;
			InTicket moved{ &into };
			a_copy(a_sample, moved);
			moved.Take();
			a_sample.Drop();
			a_sample = moved;
		};
		for (auto& track : rowBlends.All())
			for (std::size_t i = 0; i < track.count; ++i)
				move(track.sample[i], [&](const InTicket& a_from, InTicket& a_to) {
					a_to.at = static_cast<std::uint32_t>(into.rows.Grow(1));
					into.rows[a_to.at] = a_from.ticket->rows[a_from.at];
				});
		for (auto& track : blockBlends.All())
			for (std::size_t i = 0; i < track.count; ++i)
				move(track.sample[i], [&](const InTicket& a_from, InTicket& a_to) {
					const std::uint32_t groups = Blend::GroupsOf(track.numbers / 3);
					a_to.at = static_cast<std::uint32_t>(into.palettes.Grow(track.numbers));
					CopyRows(&into.palettes[a_to.at], &a_from.ticket->palettes[a_from.at], track.numbers);
					a_to.columns = static_cast<std::uint32_t>(into.columns.Grow(groups));
					std::memcpy(static_cast<void*>(&into.columns[a_to.columns]), a_from.Columns(), groups * sizeof(Blend::MatrixGroup));
				});
		CloseTicket(into);
		// The spares hold storage for a burst that no render needs again.
		constexpr std::size_t kKeptSpares = 8;
		while (spareTickets.size() > kKeptSpares) {
			std::erase_if(tickets, [&](const auto& a_ticket) { return a_ticket.get() == spareTickets.back(); });
			spareTickets.pop_back();
		}
	}

	void FrameValues::Impl::StageBlocks(Staged& a_ticket)
	{
		a_ticket.blocks.swap(sampledBlocks);
		if (a_ticket.blocks.empty())
			return;
		std::size_t rowsAt = a_ticket.palettes.Size(), groupsAt = 0;
		for (auto& block : a_ticket.blocks) {
			block.current = static_cast<std::uint32_t>(rowsAt);
			rowsAt += block.rows;
			// Past the last ticket's rows nothing was drawn.
			if (!block.drawnPrevious || 2 * (std::size_t(block.offset) + block.rows) > stagedPaletteRows) {
				block.previous = static_cast<std::uint32_t>(rowsAt);
				rowsAt += block.rows;
				continue;
			}
			// A first-person member needs only its ticket's camera: its track also places it by the drawn camera.
			const auto clock = block.clock & kClockMask;
			const bool timed = clock != kNoClock && ((block.clock & kFirstPersonRow) ? a_ticket.times.haveCamera : a_ticket.times.clock[clock - 1] > 0.0);
			if (timed && block.rows && block.rows % 3 == 0) {
				block.columns = static_cast<std::uint32_t>(groupsAt);
				groupsAt += Blend::GroupsOf(block.rows / 3);
			}
		}
		a_ticket.palettes.Grow(rowsAt - a_ticket.palettes.Size());
		a_ticket.columns.Grow(groupsAt);
		const auto& sampledRows = palettes.Get();
		const auto& kernels = Blend::Active();
		constexpr std::size_t kGrain = 64;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.StageBlocks", a_ticket.blocks.size(), kGrain, [&](std::size_t a_begin, std::size_t a_end) {
			for (std::size_t b = a_begin; b < a_end; ++b) {
				const auto& block = a_ticket.blocks[b];
				const auto at = PaletteRowsOf(block.offset, block.rows);
				CopyRows(&a_ticket.palettes[block.current], &sampledRows[at.current], block.rows);
				if (block.previous != kNotStaged)
					CopyRows(&a_ticket.palettes[block.previous], &sampledRows[at.previous], block.rows);
				if (block.columns != kNotStaged)
					kernels.prepare(sampledRows[at.current].v, block.rows / 3, PivotsOf(block.pivots), (block.clock & kFirstPersonRow) ? &a_ticket.times.camera : nullptr,
						&a_ticket.columns[block.columns]);
			}
		});
	}

	// At the end of each sampling job: what it changed in the sampled rows, for the uploads of its ticket and later ones.
	void FrameValues::Impl::StageSampled(std::uint64_t a_seq, const SampleTimes& a_times)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Stage");
		auto& next = TakeTicket();
		staged.push_back(&next);
		next.seq = a_seq;
		next.times = a_times;
		next.rowCount = rows.Size();
		next.paletteCount = palettes.Size();
		next.shadingCount = shading.Size();
		StageRuns(rows, next.rowRuns, next.rows);
		StageRuns(palettes, next.paletteRuns, next.palettes);
		StageRuns(shading, next.shadingRuns, next.shading);
		next.rowModes.reserve(next.rows.Size());
		next.rowClocks.reserve(next.rows.Size());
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
		StageBlocks(next);
		stagedPaletteRows = next.paletteCount;
		next.held.swap(sampledHeld);
		next.retired.swap(sampledRetired);
		next.fieldOwners.swap(sampledFieldOwners);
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
		while (!staged.empty() && staged.front()->seq <= a_through) {
			auto& ticket = *staged.front();
			staged.pop_front();
			if (probedAt) {
				++probed.tickets;
				probed.stagedRows += static_cast<std::uint32_t>(ticket.rows.Size());
				probed.stagedPaletteRows += static_cast<std::uint32_t>(ticket.palettes.Size());
			}
			ApplyOne(ticket, native);
			CloseTicket(ticket);
			FoldTickets();
		}
	}

	// A ticket's staged rows onto the drawn rows. Natively, a continued object's previous transform and palette are what the last upload
	// drew: the drawn row's previous while no upload sent it since, else its current.
	void FrameValues::Impl::ApplyOne(Staged& a_staged, bool a_native)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Apply");
		// A ticket kicked from a snapshot with Motion Interpolation off carries no times, so it makes no tracks and ends those it writes.
		Applying applying{ .ticket = a_staged, .native = a_native, .blend = a_native && Snapshot::PresentationClock::Available(), .heldRows = drawn.rows.Size() };
		GrowTo(drawn.rows, a_staged.rowCount);
		GrowTo(drawn.palettes, a_staged.paletteCount);
		GrowTo(drawn.shading, a_staged.shadingCount);
		if (drawn.rowSerial.size() < drawn.rows.Size())
			drawn.rowSerial.resize(drawn.rows.Size(), 0);
		if (drawn.blockSerial.size() < drawn.palettes.Size() / 2)
			drawn.blockSerial.resize(drawn.palettes.Size() / 2, 0);
		ApplyRetired(a_staged);
		NoteApplied(applying);
		ApplyRows(applying);
		CopyRuns(drawn.palettes, a_staged.paletteRuns, a_staged.palettes);
		ApplyBlocks(applying);
		ApplyHeld(a_staged);
		CopyRuns(drawn.shading, a_staged.shadingRuns, a_staged.shading);
		for (const auto& [key, resources] : a_staged.fieldOwners) {
			if (resources)
				fieldOwners[key] = resources;
			else
				fieldOwners.erase(key);
		}
		if (applying.made)
			CloseTicket(*applying.made);
		drawn.applied = a_staged.seq;
	}

	// Owners that left end their tracks before the ticket's own writes, which may start a new owner's.
	// A retired block's still entries end too: its rows may be placed again at another offset, and DrawStill would copy the old
	// block's halves over the new layout.
	void FrameValues::Impl::ApplyRetired(const Staged& a_staged)
	{
		for (const auto& retired : a_staged.retired) {
			if (retired.block) {
				blockBlends.RemoveRange(retired.first, retired.rows);
				EraseMovingBlocks(retired.first, retired.rows, false);
				EraseHeld(retired.first, retired.rows, false);
			} else {
				rowBlends.RemoveRange(retired.first, 1);
				EraseTurned(retired.first);
			}
		}
	}

	// The presentation blend's clocks: this ticket's sample times, and the time before each (a still value holds until then).
	void FrameValues::Impl::NoteApplied(const Applying& a_applying)
	{
		if (!a_applying.blend)
			return;
		const auto& times = a_applying.ticket.times;
		for (std::size_t c = 0; c < appliedTime.size(); ++c)
			if (times.clock[c] > appliedTime[c]) {
				appliedBefore[c] = appliedTime[c];
				appliedTime[c] = times.clock[c];
			}
		if (times.haveCamera) {
			appliedCameraBefore = appliedCamera;
			appliedCamera = times.camera;
		}
	}

	// It has a clock and its ticket a time on it. A first-person member needs only its ticket's camera: its track also places it by the
	// drawn camera, with Motion Interpolation off too (one sample, no blend).
	bool FrameValues::Impl::Applying::Blends(std::uint8_t a_clock) const
	{
		const auto clock = a_clock & kClockMask;
		if (!blend || clock == kNoClock)
			return false;
		return (a_clock & kFirstPersonRow) ? ticket.times.haveCamera : ticket.times.clock[clock - 1] > 0.0;
	}

	FrameValues::Impl::Staged& FrameValues::Impl::MadeTicket(Applying& a_applying)
	{
		if (!a_applying.made)
			a_applying.made = &TakeTicket();
		return *a_applying.made;
	}

	double FrameValues::Impl::HeldUntil(const Applying& a_applying, std::uint8_t a_clock) const
	{
		const std::size_t clock = (a_clock & kClockMask) - 1;
		const double before = appliedBefore[clock];
		return before > 0.0 && before < a_applying.ticket.times.clock[clock] ? before : 0.0;
	}

	void FrameValues::Impl::ApplyTurn(const Applying& a_applying, std::uint32_t a_slot, std::uint8_t a_clock, RowPrevious a_mode, const RowTurn& a_turn)
	{
		const auto& turn = a_turn.turn;
		auto& entry = turnedRows[a_slot];
		entry.block = a_turn.block;
		const auto before = std::exchange(entry.turn, turn);
		entry.changed = true;
		if (a_mode == kSampledPrevious)
			entry.drawn = false;
		const bool continues = a_mode != kSampledPrevious && before && before->size() == turn->size() && PlacementRows::TurnBones(*before) == PlacementRows::TurnBones(*turn);
		if (!(continues ? a_mode == kDrawnPrevious : (a_clock & kFirstPersonRow) != 0) || !a_applying.Blends(a_clock)) {
			if (a_mode != kKeepPrevious)
				turnBlends.erase(a_slot);
			return;
		}
		auto& track = turnBlends[a_slot];
		const auto* camera = a_applying.CameraOf(a_clock);
		const std::uint32_t blended = PlacementRows::TurnBlendedRows(*turn);
		if (track.rows != blended || track.clock != a_clock) {
			// A new one, or another size or clock in its place: start from what was drawn.
			const auto& from = continues ? before : turn;
			track = {};
			track.rows = blended;
			track.clock = a_clock;
			track.drawn.assign(from->front().data(), from->front().data() + std::size_t(blended) * 4);
			if (const double until = HeldUntil(a_applying, a_clock); until > 0.0)
				track.Add({ from }, until, camera ? &appliedCameraBefore : nullptr);
			++blendMade;
		}
		const std::size_t c = (a_clock & kClockMask) - 1;
		const auto pushed = track.Push({ turn }, a_applying.ticket.times.clock[c], appliedBefore[c], camera, [&](const InTurn& a_last, const InTurn& a_next) {
			for (std::uint32_t m = 0; m < blended / 3; ++m) {
				const float* last = a_last.Matrices() + m * 12;
				const float* next = a_next.Matrices() + m * 12;
				float lastLocal[12], nextLocal[12];
				// First-person members compare in their anchor's space, so a fast turn of the view is not a break. Only the first is a world.
				if (camera && m == 0) {
					Blend::ToCamera(track.camera[track.count - 1], last, lastLocal);
					Blend::ToCamera(*camera, next, nextLocal);
					last = lastLocal;
					next = nextLocal;
				}
				if (Blend::Discontinuous(last, next))
					return true;
			}
			return false;
		});
		blendBreaks += pushed == TurnTrack::Pushed::Broke;
	}

	void FrameValues::Impl::PushRow(Applying& a_applying, std::uint32_t a_slot, std::size_t a_at, RowPrevious a_mode, BindlessPlacement& a_held)
	{
		auto& ticket = a_applying.ticket;
		const std::uint8_t clock = ticket.rowClocks[a_at];
		const auto& row = ticket.rows[a_at];
		const auto* camera = a_applying.CameraOf(clock);
		auto* track = rowBlends.Find(a_slot);
		if (track && track->clock != clock) {
			// Another clock: start again from what was drawn, which the row holds.
			rowBlends.Remove(*track);
			track = nullptr;
		}
		if (!track) {
			// The row holds what was drawn from here until the blend.
			if (a_mode == kSampledPrevious) {
				// A new first-person member: its sampled previous is what it starts from.
				std::memcpy(a_held.world, row.previousWorld, sizeof(a_held.world));
				std::memcpy(a_held.bound, row.bound, sizeof(a_held.bound));
				std::memcpy(a_held.sunEntry, row.sunEntry, sizeof(a_held.sunEntry));
			} else if (NotDrawnSince(drawn.rowSerial[a_slot]))
				std::memcpy(a_held.world, a_held.previousWorld, sizeof(a_held.world));
			track = &rowBlends.Make(a_slot, 1);
			track->clock = clock;
			// The drawn value held until the clock's previous sample: the motion starts there.
			if (const double until = HeldUntil(a_applying, clock); until > 0.0) {
				auto& made = MadeTicket(a_applying);
				InTicket start{ &made, static_cast<std::uint32_t>(made.rows.Grow(1)) };
				made.rows[start.at] = a_held;
				start.Take();
				track->Add(start, until, camera ? &appliedCameraBefore : nullptr);
			}
			++blendMade;
		}
		// The blend writes the rest of the row.
		std::memcpy(a_held.lodFadeNode, row.lodFadeNode, sizeof(a_held.lodFadeNode));
		std::memcpy(a_held.forwardSort, row.forwardSort, sizeof(a_held.forwardSort));
		drawn.rowSerial[a_slot] = 0;

		InTicket sample{ &ticket, static_cast<std::uint32_t>(a_at) };
		sample.Take();
		const std::size_t c = (clock & kClockMask) - 1;
		const auto pushed = track->Push(sample, ticket.times.clock[c], appliedBefore[c], camera, [&](const InTicket& a_last, const InTicket& a_next) {
			const auto& last = a_last.ticket->rows[a_last.at];
			const auto& next = a_next.ticket->rows[a_next.at];
			// A row hidden or shown (the third-person body's bound radius) is a break too.
			if ((last.bound[3] == kHiddenBoundRadius) != (next.bound[3] == kHiddenBoundRadius))
				return true;
			if (!camera)
				return Blend::Discontinuous(last.world, next.world);
			// First-person members compare in their anchor's space, so a fast turn of the view is not a break.
			float lastLocal[12], nextLocal[12];
			Blend::ToCamera(track->camera[track->count - 1], last.world, lastLocal);
			Blend::ToCamera(*camera, next.world, nextLocal);
			return Blend::Discontinuous(lastLocal, nextLocal);
		});
		blendBreaks += pushed == RowTrack::Pushed::Broke;
		if (camera && pushed != RowTrack::Pushed::Replaced) {
			float local[12];
			Blend::ToCamera(*camera, row.world, local);
			Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Sample, a_slot, { local[3], local[7], local[11] });
		}
	}

	void FrameValues::Impl::ApplyRows(Applying& a_applying)
	{
		const auto& ticket = a_applying.ticket;
		if (ticket.rowRuns.empty())
			return;
		// The upload after this one sends these rows' spheres.
		const std::uint64_t sphereUpload = done.load(std::memory_order_acquire) + 1;
		auto& out = drawn.rows.Mutable();
		std::size_t at = 0, turnAt = 0;
		for (const auto& [first, count] : ticket.rowRuns) {
			for (std::uint32_t slot = first; slot < first + count; ++slot, ++at) {
				auto& held = out[slot];
				const auto& row = ticket.rows[at];
				const std::uint8_t clock = ticket.rowClocks[at];
				const auto mode = a_applying.native && slot < a_applying.heldRows ? ticket.rowModes[at] : kSampledPrevious;
				TrackSphere(sphereUpload, slot, row);
				// Only a continued row whose previous is what was drawn blends: never a new object, LOD or a particle.
				// A row that lost its clock (its record went) or its owner draws its newest value from here.
				// A first-person member always has a track while its ticket has a camera, which places it by the drawn camera.
				// Under billboards the turn's matrices blend in the row's place, and the turn writes its transform half.
				const bool turns = turnAt < ticket.turns.size() && ticket.turns[turnAt].first == slot;
				if (turns)
					ApplyTurn(a_applying, slot, clock, mode, ticket.turns[turnAt++].second);
				else {
					if (!turnedRows.empty())
						EraseTurned(slot);
					if ((mode == kDrawnPrevious || (clock & kFirstPersonRow)) && a_applying.Blends(clock)) {
						PushRow(a_applying, slot, at, mode, held);
						continue;
					}
					if (auto* track = mode == kKeepPrevious ? rowBlends.Find(slot) : nullptr) {
						// Its transform is the newest sample's still. The sun entry the blend writes comes from the samples, so a row with
						// a new one takes that sample's place.
						const auto& newest = track->Newest();
						if (std::memcmp(newest.ticket->rows[newest.at].sunEntry, row.sunEntry, sizeof(row.sunEntry)) != 0) {
							InTicket sample{ &a_applying.ticket, static_cast<std::uint32_t>(at) };
							sample.Take();
							track->ReplaceNewest(sample);
						}
						std::memcpy(held.lodFadeNode, row.lodFadeNode, sizeof(held.lodFadeNode));
						std::memcpy(held.forwardSort, row.forwardSort, sizeof(held.forwardSort));
						continue;
					}
				}
				rowBlends.RemoveRange(slot, 1);
				float previous[sizeof(BindlessPlacement::previousWorld) / sizeof(float)];
				std::memcpy(previous, mode == kKeepPrevious || NotDrawnSince(drawn.rowSerial[slot]) ? held.previousWorld : held.world, sizeof(previous));
				held = row;
				if (mode != kSampledPrevious)
					std::memcpy(held.previousWorld, previous, sizeof(previous));
				if (!turns && mode == kDrawnPrevious && std::memcmp(held.world, held.previousWorld, sizeof(held.world)) != 0)
					drawn.moving.push_back(slot);
				drawn.rowSerial[slot] = ticket.seq;
			}
			drawn.rows.MarkRange(first, count);
		}
	}

	void FrameValues::Impl::ApplyBlocks(Applying& a_applying)
	{
		const auto& ticket = a_applying.ticket;
		if (ticket.blocks.empty())
			return;
		auto& out = drawn.palettes.Mutable();
		for (const auto& block : ticket.blocks) {
			const auto at = PaletteRowsOf(block.offset, block.rows);
			auto* current = &out[at.current];
			auto* previous = &out[at.previous];
			auto& serial = drawn.blockSerial[block.offset];
			// A skin's rows here now: no held copy may write over them.
			EraseHeld(block.offset, block.rows, false);
			if (block.previous != kNotStaged) {
				// A new skin in the block, or one whose previous half is sampled: its newest value from here. A recycled block can start
				// inside an older one's rows, so every track it overlaps ends, and every still entry of another block's shape.
				blockBlends.RemoveRange(block.offset, block.rows);
				EraseMovingBlocks(block.offset, block.rows, true);
				CopyRows(current, &ticket.palettes[block.current], block.rows);
				CopyRows(previous, &ticket.palettes[block.previous], block.rows);
			} else if (a_applying.blend && block.columns != kNotStaged) {
				// The block holds what was drawn from here until the blend.
				if (NotDrawnSince(serial))
					CopyRows(current, previous, block.rows);
				serial = 0;
				PushBlock(a_applying, block, current->v);
				continue;
			} else {
				blockBlends.RemoveRange(block.offset, block.rows);
				if (!NotDrawnSince(serial))
					CopyRows(previous, current, block.rows);
				CopyRows(current, &ticket.palettes[block.current], block.rows);
				if (std::memcmp(current, previous, std::size_t(block.rows) * sizeof(PaletteRow)) != 0)
					drawn.movingBlocks.emplace_back(block.offset, block.rows);
			}
			serial = ticket.seq;
			drawn.palettes.MarkRange(at.current, 2ull * block.rows);
		}
	}

	void FrameValues::Impl::PushBlock(Applying& a_applying, const StagedBlock& a_block, const float* a_current)
	{
		auto& ticket = a_applying.ticket;
		const auto& kernels = Blend::Active();
		const std::uint32_t matrices = a_block.rows / 3;
		const auto* camera = a_applying.CameraOf(a_block.clock);
		// Copies the block's rows into the made ticket, with the columns of a_block's pivots.
		const auto make = [&](const float* a_rows, const BlendCamera* a_camera) {
			auto& made = MadeTicket(a_applying);
			InTicket sample{ &made, static_cast<std::uint32_t>(made.palettes.Grow(a_block.rows)), static_cast<std::uint32_t>(made.columns.Grow(Blend::GroupsOf(matrices))) };
			std::memcpy(made.palettes[sample.at].v, a_rows, std::size_t(a_block.rows) * sizeof(PaletteRow));
			kernels.prepare(a_rows, matrices, PivotsOf(a_block.pivots), a_camera, &made.columns[sample.columns]);
			sample.Take();
			return sample;
		};
		auto* track = blockBlends.Find(a_block.offset);
		if (!track || track->first != a_block.offset || track->numbers != a_block.rows || track->clock != a_block.clock) {
			// A new one, or another size or clock in its place: start from what was drawn, which the block's rows hold.
			blockBlends.RemoveRange(a_block.offset, a_block.rows);
			track = &blockBlends.Make(a_block.offset, a_block.rows);
			track->clock = a_block.clock;
			if (const double until = HeldUntil(a_applying, a_block.clock); until > 0.0) {
				const auto* before = camera ? &appliedCameraBefore : nullptr;
				track->Add(make(a_current, before), until, before);
			}
			++blendMade;
		} else if (track->pivots != a_block.pivots &&
				   !(track->pivots && a_block.pivots && std::memcmp(track->pivots->data(), a_block.pivots->data(), std::size_t(matrices) * 3 * sizeof(float)) == 0)) {
			// The older samples' columns hold the images of their own pivots, and a blend is about one: the newest.
			for (std::size_t i = 0; i < track->count; ++i) {
				auto& sample = track->sample[i];
				const auto remade = make(sample.Palette(), camera ? &track->camera[i] : nullptr);
				sample.Drop();
				sample = remade;
			}
		}
		track->pivots = a_block.pivots;
		InTicket sample{ &ticket, a_block.current, a_block.columns };
		sample.Take();
		const std::size_t c = (a_block.clock & kClockMask) - 1;
		// First-person columns are in their anchor's space, so a fast turn of the view is not a break.
		const auto pushed = track->Push(sample, ticket.times.clock[c], appliedBefore[c], camera,
			[&](const InTicket& a_last, const InTicket& a_next) { return kernels.jumps(a_last.Columns(), a_next.Columns(), matrices, Blend::kJump); });
		blendBreaks += pushed == BlockTrack::Pushed::Broke;
	}

	// The class blocks' copies, the newest replacing the older. A recycled block can start inside an older one's rows.
	void FrameValues::Impl::ApplyHeld(const Staged& a_staged)
	{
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
}
