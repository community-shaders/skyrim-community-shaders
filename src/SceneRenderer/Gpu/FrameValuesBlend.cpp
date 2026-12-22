// The frame values' presentation blend: each upload's moving rows, palette blocks and billboard turns drawn between their samples at
// the render's presentation time, by the CPU's widest kernels (Blend/Kernels.h).

#include "SceneRenderer/Gpu/FrameValuesImpl.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Observe/PoseEvents.h"
#include "SceneRenderer/Render/Direct/CullSimd.h"
#include "Utils/Switches.h"

#include <bit>

namespace SceneRenderer
{
	const Blend::Kernels& Blend::Active()
	{
		static const Blend::Kernels& kernels = [] -> const Blend::Kernels& {
			const bool scalar = ::Switches::Value("CS_SIMD_LEVEL") == "scalar";
			const auto level = Direct::Simd::Supported();
			logger::info("[DCLF] presentation blend: {} kernels", scalar ? "scalar" : org::cpu::NameOf(level));
			return scalar ? Blend::kScalar : Blend::Of(level);
		}();
		return kernels;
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

	// Native, after the blend: what a render draws in a palette block, and whether it is its samples' blend.
	bool FrameValues::Impl::ReadDrawnPalette(const Job& a_job, std::uint32_t a_offset, std::uint32_t a_rows, ::DCLF::Diagnostics::DrawnPalette& a_out, std::vector<float>& a_scratch)
	{
		const auto at = PaletteRowsOf(a_offset, a_rows);
		if (std::size_t(at.previous) + a_rows > drawn.palettes.Size() || std::size_t(at.current) + a_rows > drawn.palettes.Size())
			return false;
		const std::size_t floats = std::size_t(a_rows) * 4;
		const auto same = [&](const float* a_expected) { return std::memcmp(a_out.rows.data(), a_expected, floats * sizeof(float)) == 0; };
		a_out = { .rows = { drawn.palettes.Get()[at.current].v, floats } };
		const auto* entry = BlockTrackOf(a_offset, a_rows);
		if (!entry)
			return true;
		a_out.blending = true;
		a_out.firstPerson = (entry->clock & kFirstPersonRow) != 0;
		a_out.turned = a_job.bodyTurn.valid && a_job.bodyTurn.yaw != 0.0f && (entry->clock & kPlayerBody);
		a_out.samples = entry->count;
		// The track after BlendDrawn holds the pair this render drew between, oldest first (Snapshot::PairStart).
		for (std::size_t i = 0; i < std::min<std::size_t>(entry->count, 2); ++i) {
			a_out.time[i] = entry->time[i];
			a_out.palette[i] = { entry->sample[i].Palette(), floats };
		}
		a_out.matchesNewest = same(entry->Newest().Palette());
		const auto& frame = a_job.present;
		if (entry->count < 2 || !frame.active)
			return true;
		a_out.alpha = frame.Alpha(static_cast<Snapshot::PresentationClock::Clock>((entry->clock & kClockMask) - 1), entry->time[0], entry->time[1]);
		const auto* pivots = entry->pivots && entry->pivots->size() * 12 == floats ? entry->pivots->data() : nullptr;
		a_out.pivots = pivots != nullptr;
		a_scratch.resize(floats);
		for (std::size_t m = 0; m < floats / 12; ++m)
			Blend::LerpMatrix(entry->sample[0].Palette() + m * 12, entry->sample[1].Palette() + m * 12, a_out.alpha, a_scratch.data() + m * 12, pivots ? pivots[m].data() : nullptr);
		a_out.matchesBlend = same(a_scratch.data());
		return true;
	}

	// Native, after the blend: a test's wrong palette, then the event for a recorder.
	void FrameValues::Impl::NotifyPalettesDrawn(const Job& a_job)
	{
		using ::DCLF::Diagnostics::PalettesDrawn;
		if (!::DCLF::Diagnostics::Armed<PalettesDrawn>())
			return;
		std::vector<float> scratch;
		if (std::uint32_t offset = 0; Policy::poseFaults.palette && Policy::poseFaults.palette(offset, scratch)) {
			const auto rows = static_cast<std::uint32_t>(scratch.size() / 4);
			if (const auto at = PaletteRowsOf(offset, rows); std::size_t(at.current) + rows <= drawn.palettes.Size()) {
				std::memcpy(drawn.palettes.Mutable()[at.current].v, scratch.data(), scratch.size() * sizeof(float));
				drawn.palettes.MarkRange(at.current, rows);
			}
		}
		const std::function<bool(std::uint32_t, std::uint32_t, ::DCLF::Diagnostics::DrawnPalette&)> read =
			[&](std::uint32_t a_offset, std::uint32_t a_rows, ::DCLF::Diagnostics::DrawnPalette& a_out) { return ReadDrawnPalette(a_job, a_offset, a_rows, a_out, scratch); };
		::DCLF::Diagnostics::Notify(PalettesDrawn{ a_job.seq, read });
	}

	template <class S>
	Blend::Drawn FrameValues::Impl::Blending::At(Blend::Track<S>& a_track) const
	{
		const bool firstPerson = a_track.clock & kFirstPersonRow;
		if (reset && a_track.count > 1)
			a_track.DropOldest(a_track.count - 1u, firstPerson);
		return a_track.At(job.present.present[(a_track.clock & kClockMask) - 1], job.present.active, firstPerson);
	}

	/** @brief Rows waiting for the kernel, and what their marks and redone values need. */
	struct FrameValues::Impl::RowBatch
	{
		Blend::RowBatch rows;
		std::uint32_t slot[Blend::kGroup];
		const float* newest[Blend::kGroup];
	};

	void FrameValues::Impl::FlushRows(RowBatch& a_batch, const Blend::Kernels& a_kernels)
	{
		if (!a_batch.rows.count)
			return;
		auto [changed, redo] = a_kernels.rows(a_batch.rows);
		for (; redo; redo &= redo - 1) {
			const auto i = static_cast<std::uint32_t>(std::countr_zero(redo));
			float value[Blend::kRowBlendWidth];
			Blend::BlendRow(a_batch.rows.a[i], a_batch.rows.b[i], a_batch.rows.alpha[i], value);
			// Hidden bounds are never lerped: a hidden row keeps the newest bound.
			if (value[15] == kHiddenBoundRadius)
				std::memcpy(value + 12, a_batch.newest[i] + Blend::kRowBound, 4 * sizeof(float));
			std::memcpy(a_batch.rows.out[i] + Blend::kRowWorld, value, 12 * sizeof(float));
			std::memcpy(a_batch.rows.out[i] + Blend::kRowBound, value + 12, 8 * sizeof(float));
			changed |= 1u << i;
		}
		for (; changed; changed &= changed - 1)
			drawn.rows.Mark(a_batch.slot[std::countr_zero(changed)]);
		a_batch.rows.count = 0;
	}

	void FrameValues::Impl::RowValue(const Blending& a_blending, const RowTrack& a_track, const Blend::Drawn& a_drawn, float (&a_out)[Blend::kRowBlendWidth])
	{
		const float* newest = a_track.Newest().Row();
		const float* a = a_drawn.pair ? a_track.sample[0].Row() : newest;
		const float* b = a_drawn.pair ? a_track.sample[1].Row() : newest;
		if (a_track.clock & kFirstPersonRow) {
			// place x lerp(eyeA^-1 MA, eyeB^-1 MB), each anchor a first-person eye with its camera's rotation and place the render's:
			// the members stay locked to the first-person view however the camera moved between the samples, and how far the eye
			// trailed the camera in each sample does not reach the screen.
			const auto& ca = a_track.camera[a_drawn.pair ? 0 : a_track.count - 1];
			const auto& cb = a_track.camera[a_drawn.pair ? 1 : a_track.count - 1];
			float la[12], lb[12];
			Blend::ToCamera(cb, b, lb);
			if (a_drawn.pair) {
				float mixed[12];
				Blend::ToCamera(ca, a, la);
				Blend::LerpMatrix(la, lb, a_drawn.alpha, mixed);
				Blend::FromCamera(a_blending.place, mixed, a_out);
			} else
				Blend::FromCamera(a_blending.place, lb, a_out);
			// The bound and the sun entry: centres in the camera's space, the larger radius.
			for (const std::size_t sphere : { 0u, 4u }) {
				const float* sa = a + Blend::kRowBound + sphere;
				const float* sb = b + Blend::kRowBound + sphere;
				float pa[3], pb[3];
				Blend::PointToCamera(cb, sb, pb);
				if (a_drawn.pair) {
					Blend::PointToCamera(ca, sa, pa);
					for (int k = 0; k < 3; ++k)
						pb[k] = pa[k] + (pb[k] - pa[k]) * a_drawn.alpha;
				}
				Blend::PointFromCamera(a_blending.place, pb, a_out + 12 + sphere);
				a_out[12 + sphere + 3] = (std::max)(sa[3], sb[3]);
			}
		} else if (a_drawn.pair)
			Blend::BlendRow(a, b, a_drawn.alpha, a_out);
		else {
			std::memcpy(a_out, newest, 12 * sizeof(float));
			std::memcpy(a_out + 12, newest + Blend::kRowBound, 8 * sizeof(float));
		}
		// Hidden bounds are never lerped: a hidden row keeps the newest bound.
		if (a_drawn.pair && (a[Blend::kRowBound + 3] == kHiddenBoundRadius || b[Blend::kRowBound + 3] == kHiddenBoundRadius))
			std::memcpy(a_out + 12, newest + Blend::kRowBound, 4 * sizeof(float));
		if (a_blending.Turns(a_track.clock)) {
			Blend::TurnMatrix(a_blending.bodyTurn, a_out);
			Blend::TurnPoint(a_blending.bodyTurn, a_out + 12);
			Blend::TurnPoint(a_blending.bodyTurn, a_out + 16);
		}
	}

	void FrameValues::Impl::BlendRows(const Blending& a_blending)
	{
		if (rowBlends.Empty())
			return;
		blendRows += rowBlends.Size();
		auto& out = drawn.rows.Mutable();
		RowBatch batch;
		auto& tracks = rowBlends.All();
		for (std::size_t t = 0; t < tracks.size();) {
			auto& track = tracks[t];
			const std::uint32_t slot = track.first;
			const auto at = a_blending.At(track);
			if (a_blending.newest)
				std::memcpy(a_blending.newest->worlds[slot].data(), track.Newest().Row(), 12 * sizeof(float));
			const bool firstPerson = track.clock & kFirstPersonRow, turns = a_blending.Turns(track.clock);
			if (at.pair && !firstPerson && !turns) {
				(void)track.NoteDrawn(false);
				auto& i = batch.rows.count;
				batch.slot[i] = slot;
				batch.newest[i] = track.Newest().Row();
				batch.rows.a[i] = track.sample[0].Row();
				batch.rows.b[i] = track.sample[1].Row();
				batch.rows.out[i] = out[slot].world;
				batch.rows.alpha[i] = at.alpha;
				if (++i == Blend::kGroup)
					FlushRows(batch, a_blending.kernels);
				++t;
				continue;
			}
			float value[Blend::kRowBlendWidth];
			RowValue(a_blending, track, at, value);
			if (firstPerson) {
				float local[12];
				Blend::ToCamera(a_blending.place, value, local);
				Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::Member, slot, { local[3], local[7], local[11] });
			}
			if (Blend::PutRow(value, out[slot].world))
				drawn.rows.Mark(slot);
			// A first-person member stays: the drawn camera places it every render. A turned body is never still: it leaves once the turn ends.
			if (track.NoteDrawn(!at.pair && !turns) && !firstPerson)
				rowBlends.Remove(track);
			else
				++t;
		}
		FlushRows(batch, a_blending.kernels);
	}

	void FrameValues::Impl::RedoMatrices(const Blending& a_blending, const BlockTrack& a_track, const Blend::Drawn& a_drawn, float* a_current) const
	{
		const float* a = a_track.sample[0].Palette();
		const float* b = a_track.sample[1].Palette();
		const bool firstPerson = a_track.clock & kFirstPersonRow;
		for (std::size_t w = 0; w < (a_track.numbers / 3 + 63) / 64; ++w)
			for (std::uint64_t left = blendRedo[w]; left; left &= left - 1) {
				const std::size_t m = w * 64 + static_cast<std::size_t>(std::countr_zero(left));
				const float* ma = a + m * 12;
				const float* mb = b + m * 12;
				float la[12], lb[12], mixed[12];
				if (firstPerson) {
					Blend::ToCamera(a_track.camera[0], ma, la);
					Blend::ToCamera(a_track.camera[1], mb, lb);
					ma = la;
					mb = lb;
				}
				// The pivots are in skin space, which the camera moves leave alone.
				Blend::LerpMatrix(ma, mb, a_drawn.alpha, mixed, a_track.pivots ? (*a_track.pivots)[m].data() : nullptr);
				float* out = a_current + m * 12;
				if (firstPerson)
					Blend::FromCamera(a_blending.place, mixed, out);
				else
					std::memcpy(out, mixed, sizeof(mixed));
				if (a_blending.Turns(a_track.clock))
					Blend::TurnMatrix(a_blending.bodyTurn, out);
			}
	}

	void FrameValues::Impl::BlendBlocks(const Blending& a_blending)
	{
		if (blockBlends.Empty())
			return;
		blendBlocks += blockBlends.Size();
		auto& out = drawn.palettes.Mutable();
		auto& tracks = blockBlends.All();
		for (std::size_t t = 0; t < tracks.size();) {
			auto& track = tracks[t];
			const auto place = PaletteRowsOf(track.first, track.numbers);
			const auto at = a_blending.At(track);
			const bool firstPerson = track.clock & kFirstPersonRow, turns = a_blending.Turns(track.clock);
			const std::uint32_t matrices = track.numbers / 3;
			if (blendRedo.size() < (matrices + 63) / 64)
				blendRedo.resize((matrices + 63) / 64);
			// Element-wise per matrix, a matrix turning about its bone: records are final matrices with no hierarchy.
			Blend::BlockBlend blend;
			blend.a = at.pair ? track.sample[0].Columns() : nullptr;
			blend.b = at.pair ? track.sample[1].Columns() : track.Newest().Columns();
			blend.alpha = at.alpha;
			blend.matrices = matrices;
			blend.pivots = track.pivots != nullptr;
			blend.place = firstPerson ? &a_blending.place : nullptr;
			blend.turn = turns ? &a_blending.bodyTurn : nullptr;
			blend.current = out[place.current].v;
			blend.previous = out[place.previous].v;
			blend.redo = blendRedo.data();
			bool changed = a_blending.kernels.block(blend);
			if (at.pair && std::ranges::any_of(std::span(blendRedo).first((matrices + 63) / 64), [](std::uint64_t a_bits) { return a_bits != 0; })) {
				RedoMatrices(a_blending, track, at, blend.current);
				changed = true;
			}
			if (changed)
				drawn.palettes.MarkRange(place.current, 2ull * track.numbers);
			if (a_blending.newest) {
				auto& rowsMade = a_blending.newest->blocks[track.first];
				rowsMade.resize(track.numbers);
				std::memcpy(rowsMade.data(), track.Newest().Palette(), std::size_t(track.numbers) * sizeof(PaletteRow));
			}
			if (track.NoteDrawn(!at.pair && !turns) && !firstPerson)
				blockBlends.Remove(track);
			else
				++t;
		}
	}

	// A turn's matrices: the value stays in the track, where TurnDrawn takes it.
	void FrameValues::Impl::BlendTurns(const Blending& a_blending)
	{
		blendRows += turnBlends.size();
		for (auto it = turnBlends.begin(); it != turnBlends.end();) {
			auto& track = it->second;
			const auto at = a_blending.At(track);
			const bool firstPerson = track.clock & kFirstPersonRow, turns = a_blending.Turns(track.clock);
			const std::size_t newest = track.count - 1u, first = at.pair ? 0 : newest, second = at.pair ? 1 : newest;
			const float* a = track.sample[first].Matrices();
			const float* b = track.sample[second].Matrices();
			float* out = track.drawn.data();
			for (std::size_t m = 0; m < track.rows / 3; ++m, a += 12, b += 12, out += 12) {
				float la[12], lb[12], mixed[12];
				const float *ma = a, *mb = b;
				// Only the first matrix is in world space: the first-person anchors and the body's turn are its alone.
				const bool placed = firstPerson && m == 0;
				if (placed) {
					Blend::ToCamera(track.camera[first], a, la);
					Blend::ToCamera(track.camera[second], b, lb);
					ma = la;
					mb = lb;
				}
				if (at.pair)
					Blend::LerpMatrix(ma, mb, at.alpha, mixed);
				else
					std::memcpy(mixed, mb, sizeof(mixed));
				if (placed)
					Blend::FromCamera(a_blending.place, mixed, out);
				else
					std::memcpy(out, mixed, sizeof(mixed));
				if (turns && m == 0)
					Blend::TurnMatrix(a_blending.bodyTurn, out);
			}
			if (track.NoteDrawn(!at.pair && !turns) && !firstPerson)
				it = turnBlends.erase(it);
			else
				++it;
		}
	}

	// Native, once per upload, after DrawStill: every track draws its pair around the render's presentation time. The previous value is
	// what the last upload drew. A render draws its ticket's row set, with values blended to presentation time.
	void FrameValues::Impl::BlendDrawn(const Job& a_job)
	{
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Rows, rowBlends.Size());
		Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Palettes, blockBlends.Size());
		if (rowBlends.Empty() && blockBlends.Empty() && turnBlends.empty())
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.Blend");
		const auto start = std::chrono::steady_clock::now();
		if (probedAt) {
			probed.blendRows = static_cast<std::uint32_t>(rowBlends.Size() + turnBlends.size());
			probed.blendBlocks = static_cast<std::uint32_t>(blockBlends.Size());
			for (const auto& track : blockBlends.All())
				probed.blendPaletteRows += track.numbers;
		}
		const bool bodyTurns = a_job.bodyTurn.valid && a_job.bodyTurn.yaw != 0.0f;
		const auto made = newestWanted.load(std::memory_order_relaxed) ? std::make_shared<Newest>() : nullptr;
		const Blending blending{ .job = a_job,
			.kernels = Blend::Active(),
			// First-person members are placed at the render's first-person anchor, which its first-person view draws from.
			.place = a_job.havePlace ? a_job.place : appliedCamera,
			.reset = a_job.present.epoch != std::exchange(blendEpoch, a_job.present.epoch),
			.bodyTurns = bodyTurns,
			.bodyTurn = Blend::HeadingOf(bodyTurns ? a_job.bodyTurn.yaw : 0.0f, a_job.bodyTurn.pivot.x, a_job.bodyTurn.pivot.y),
			.newest = made.get() };
		BlendRows(blending);
		EndStep(StallProbe::ValuesStep::BlendRows);
		BlendBlocks(blending);
		BlendTurns(blending);
		newest = made;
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
				PlacementRows::TurnTo(*entry.turn, blend != turnBlends.end() ? blend->second.drawn.data() : entry.turn->front().data(), viewer, entry.world, entry.bound,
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
}
