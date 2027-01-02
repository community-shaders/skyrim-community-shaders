// Frame anchors: the stages' frame work. Each stage takes a schedule at Begin, taps stage the clients' values, and the last tap commits
// them and submits its work.

#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/ResourceCleanupQueue.h>

#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/SlotParity.h"
#include "RenderGraph/FrameStaging.h"
#include "Utils/Hash.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <algorithm>
#include <bit>
#include <optional>
#include <ranges>
#include <utility>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		/** @brief A client with work at this run. */
		struct RunClient
		{
			std::shared_ptr<const ClientDesc> desc;
			std::array<StepMask, kDeclared> steps{};  // Client::steps
		};

		/** @brief How deep the calling thread is in Run or Tap. */
		thread_local std::uint32_t t_runDepth = 0;

		struct RunDepthScope
		{
			RunDepthScope() { ++t_runDepth; }
			~RunDepthScope() { --t_runDepth; }
			RunDepthScope(const RunDepthScope&) = delete;
			RunDepthScope& operator=(const RunDepthScope&) = delete;
		};

		/** @brief The host writes a stage's staging run for the scope. */
		struct StagingScope
		{
			StagingScope(State& a_state, std::uint32_t a_declared) :
				host(*a_state.host) { host.UseRun(a_state.stagingRun[a_declared]); }
			~StagingScope() { host.EndHeldRun(); }
			org::GraphHost& host;
		};

		/** @brief Turns off in a_fields what a_key leaves out of a_clients' passes. */
		template <class Clients>
		void CutToKey(SegmentFields& a_fields, const BuildKey* a_key, const Clients& a_clients)
		{
			if (!a_key || a_key->all)
				return;
			for (std::size_t i = 0; i < a_clients.size(); ++i) {
				const auto [present, rows] = KeyPart(a_key, *a_clients[i], i);
				const auto& own = a_clients[i]->passRows;
				for (std::size_t w = 0; w < 4; ++w)
					a_fields.rows[w] &= ~(own[w] & ~rows[w]);
				if (!present && i < RenderGraph::Frame::kSegmentClients) {
					a_fields.clientsOn &= ~(std::uint64_t{ 1 } << i);
					a_fields.instances[i] = 0;
				}
			}
		}

		/** @brief A declared segment's fields against its attached build. a_keyed cuts them to what the build's key has present. */
		SegmentFields DescribeDeclared(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, std::uint32_t a_parity, bool a_keyed = true)
		{
			if (!a_state.host)
				return { .declared = a_declaredByKind };
			const auto built = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire);
			return DescribeDeclaredFrom(a_state, a_declared, a_declaredByKind, built.get(), a_state.host->BuildGeneration(EpochOfDeclared(a_declared)), a_keyed,
				a_parity);
		}

		/** @brief Whether a recording that may still run has to be made again: a relocation moved a backing it bound, or the timestamp mode
		*  changed. */
		bool OutOfDate(const org::GraphHost& a_host, const org::EpochRecording& a_recording, std::uint32_t a_slot)
		{
			return !a_host.EpochRecordingBackingsCurrent(a_recording, a_slot) || !a_host.EpochRecordingTimestampsCurrent(a_recording);
		}

		/** @brief The serial of the older revision whose named versions a_recording holds, or 0. It keeps all of them alive, also the
		*  replaced ones. */
		std::uint64_t HeldOlderRevision(const std::shared_ptr<const org::EpochRecording>& a_recording)
		{
			const auto* data = a_recording && a_recording->revision ? a_recording->revision->Get<SegmentHostData>() : nullptr;
			if (!data || !data->versions)
				return 0;
			return data->versionsSerial != RenderGraph::Frame::Revision::Mark().revision ? data->versionsSerial : 0;
		}

		/** @brief Names the clients whose clientsOn bits differ between two descriptions, as " (on: a, b; off: c)", or empty. */
		std::string ClientsTurned(const State& a_state, std::uint32_t a_declared, const SegmentFields& a_before, const SegmentFields& a_after)
		{
			const std::uint64_t changed = a_before.clientsOn ^ a_after.clientsOn;
			const auto built = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire);
			if (!changed || !built)
				return {};
			const auto& clients = SegmentClients(*built->snapshot, a_declared);
			std::string on, off;
			for (std::size_t i = 0; i < clients.size() && i < RenderGraph::Frame::kSegmentClients; ++i) {
				if (!(changed >> i & 1u))
					continue;
				auto& list = (a_after.clientsOn >> i & 1u) ? on : off;
				list += fmt::format("{}{} (bit {})", list.empty() ? "" : ", ", clients[i]->id, i);
			}
			return fmt::format(" (on: {}; off: {})", on.empty() ? "none" : on, off.empty() ? "none" : off);
		}

		/** @brief A segment's schedule for this frame. A slot keeps its schedule until its recording of the new description is ready. Graph 0
		*  in the result means the segment is absent this frame. */
		SegmentFields Schedule(State& a_state, std::uint32_t a_declared, bool a_world, const RenderGraph::Frame::Description& a_frame)
		{
			const auto segment = static_cast<SegmentId>(a_declared);
			auto& host = *a_state.host;
			const std::uint32_t slot = a_frame.slot;
			auto& active = a_state.schedule[a_declared][slot];
			auto& recordings = a_state.declaredRecordings[a_declared];
			// Builds attach only at a frame boundary, before this.
			if (active.recording && !host.EpochRecordingCurrent(*active.recording))
				active = {};
			// Versions change only with a frame revision, which installs every member stage's recordings for them.
			if (active.recording && !host.EpochRecordingVersionsCurrent(*active.recording, slot)) {
				Driver::NoteTapError(Driver::TapError::StaleRecording, segment,
					fmt::format("slot {} of its graph took a version outside a frame revision; versions change only with a revision",
						host.EpochRecordingStaleVersion(*active.recording, slot)));
				active = {};
			}
			// A staged build switches in with a frame revision, recorded for every slot. Until then the slots keep the attached build's schedule.
			const auto epoch = EpochOfDeclared(a_declared);
			const bool stillStaged = a_world && host.StagedGeneration(epoch) != 0;
			// The full description, and the one cut to the attached build's key. Taps treat the difference as lagged work.
			a_state.frameWanted[a_declared] = DescribeDeclared(a_state, a_declared, a_world, a_frame.parity, false);
			SegmentFields wanted = a_state.frameWanted[a_declared];
			// It changes only at a frame boundary, before this.
			const auto attached = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire);
			if (a_world && wanted.graph && attached)
				CutToKey(wanted, attached->key.get(), SegmentClients(*attached->snapshot, a_declared));
			// A stage outside its frame kinds gets a first schedule recorded ahead for every slot, so it is never blank after a kind switch.
			if (!a_world && host.StagedGeneration(epoch) == 0) {
				const SegmentFields ahead = DescribeDeclared(a_state, a_declared, true, a_frame.parity);
				for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight && ahead.graph; ++s) {
					auto& kept = a_state.schedule[a_declared][s];
					if (kept.recording && host.EpochRecordingCurrent(*kept.recording) && !OutOfDate(host, *kept.recording, s) &&
						!HeldOlderRevision(kept.recording))
						continue;
					// The other parity's slots are described in the next frame.
					if (RenderGraph::Frame::ParityOfSlot(s) != a_frame.parity)
						continue;
					const auto entry = RequestDeclared(a_state, a_declared, ahead, s, a_frame.frame, " (ahead, for the next frame of its kinds)");
					auto ready = recordings.cache.RecordingOf(*entry);
					if (ready && host.EpochRecordingCurrent(*ready) && host.EpochRecordingVersionsCurrent(*ready, s) && !OutOfDate(host, *ready, s))
						kept = { ahead, std::move(ready), attached->snapshot };
				}
			}
			if (!wanted.declared || !wanted.graph)
				return wanted;
			// These three keep running, are recorded again, and switch once that is ready. A stage that was a member of an older revision and not
			// of the newer one still holds the older one's versions.
			const std::uint64_t heldRevision = HeldOlderRevision(active.recording);
			const bool backingsMoved = active.recording && !host.EpochRecordingBackingsCurrent(*active.recording, slot);
			const bool retimed = active.recording && !host.EpochRecordingTimestampsCurrent(*active.recording);
			bool waits = false;
			// The current slot's is wanted.
			const auto describe = [&](std::uint32_t a_parity) { return DescribeDeclared(a_state, a_declared, a_world, a_parity); };
			RenderGraph::Frame::SlotDescriptions<SegmentFields, decltype(describe)> bySlot(describe);
			bySlot.Set(slot, wanted);
			if (!(active.recording && active.fields == wanted && !heldRevision && !backingsMoved && !retimed) && !stillStaged) {
				std::shared_ptr<SegmentRecording> entry;
				for (std::uint32_t ahead = 0; ahead < RenderGraphRuntime::kGameFramesInFlight; ++ahead) {
					const std::uint32_t s = (slot + ahead) % RenderGraphRuntime::kGameFramesInFlight;
					auto requested = RequestDeclared(a_state, a_declared, bySlot.Of(s), s, a_frame.frame, "");
					if (ahead == 0)
						entry = std::move(requested);
				}
				// Slot 0's description stands for the wait.
				const auto hash = RenderGraph::Frame::FieldsHash(bySlot.Of(0));
				if (a_state.waitHash[a_declared] != hash) {
					a_state.waitHash[a_declared] = hash;
					a_state.waitFrame[a_declared] = a_frame.frame;
				}
				auto ready = recordings.cache.RecordingOf(*entry);
				waits = !(ready && host.EpochRecordingCurrent(*ready) && host.EpochRecordingVersionsCurrent(*ready, slot) &&
						  !OutOfDate(host, *ready, slot));
				if (!waits) {
					const auto what = backingsMoved && active.fields == wanted ? std::string("recorded again after a relocation") :
					                  heldRevision && active.recording && active.fields == wanted ?
					                                                             fmt::format("recorded again off revision {}'s named versions", heldRevision) :
					                  retimed && active.fields == wanted ? std::string("recorded again for another timestamp mode") :
					                  active.recording                   ? RenderGraph::Frame::DiffFields(active.fields, wanted) + ClientsTurned(a_state, a_declared, active.fields, wanted) :
					                                                       fmt::format("the slot's first schedule on build {}", wanted.graph);
					active = { wanted, std::move(ready), attached->snapshot };
					Driver::NoteSwitch(segment, a_frame.frame, slot, a_frame.frame - a_state.waitFrame[a_declared], what);
					// The UI stage switches its other slots at this boundary too.
					for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight && declaredInfo[a_declared].switchesEverySlot; ++s) {
						auto& other = a_state.schedule[a_declared][s];
						if (s == slot)
							continue;
						const auto& otherWanted = bySlot.Of(s);
						if (other.recording && other.fields == otherWanted)
							continue;
						const auto otherEntry = RequestDeclared(a_state, a_declared, otherWanted, s, a_frame.frame, "");
						auto otherReady = recordings.cache.RecordingOf(*otherEntry);
						if (otherReady && host.EpochRecordingCurrent(*otherReady) && host.EpochRecordingVersionsCurrent(*otherReady, s))
							other = { otherWanted, std::move(otherReady), active.built };
					}
				}
			}
			// The next wait for the same description counts from its own frame.
			if (a_state.waitHash[a_declared] && !waits) {
				const auto runs = [&](std::uint32_t a_slot) {
					const auto& scheduled = a_state.schedule[a_declared][a_slot];
					return scheduled.recording && scheduled.fields == bySlot.Of(a_slot);
				};
				if (std::ranges::all_of(std::views::iota(0u, RenderGraphRuntime::kGameFramesInFlight), runs))
					a_state.waitHash[a_declared] = 0;
			}
			if (!active.recording) {
				wanted.graph = 0;
				return wanted;
			}
			a_state.frameRecording[a_declared] = active.recording;
			a_state.frameBuilt[a_declared] = active.built;
			// Named now: a stage that does not run every frame would otherwise find the ticket prepared for another copy at its commit, and wait.
			host.SetEpochCopy(EpochOfDeclared(a_declared), slot);
			return active.fields;
		}

		/** @brief Seconds of a stage's own clock that a pass no frame wants stays present. */
		constexpr double kKeyHold = 10.0;

		/**
		* @brief A stage's key at Begin. Passes wanted within kKeyHold stay present. A build is asked for when the key wants a pass the newest
		* build lacks. Unused passes drop only at the stage's first key or at a load: opening a menu must not cost a build.
		*/
		void UpdateKey(State& a_state, std::uint32_t a_declared, bool a_inRecipe, const RenderGraph::Frame::Description& a_frame)
		{
			if (!a_state.host)
				return;
			auto& use = a_state.keyUse[a_declared];
			const auto snapshot = a_state.snapshot.load(std::memory_order_acquire);
			if (!snapshot)
				return;
			const auto& info = declaredInfo[a_declared];
			const auto& clients = SegmentClients(*snapshot, a_declared);
			std::erase_if(use.clients, [&](const KeyUse::Client& a_client) { return std::ranges::find(clients, a_client.desc) == clients.end(); });
			const bool load = Driver::LoadStartedLastFrame();
			if (a_inRecipe) {
				const auto now = std::chrono::steady_clock::now();
				if (use.last != std::chrono::steady_clock::time_point{})
					use.clock += (std::min)(0.1, std::chrono::duration<double>(now - use.last).count());
				use.last = now;
				// Every client registered now, as a build with every pass would hold them.
				const StageBuilt unbuilt{ .snapshot = snapshot };
				a_state.describingKey = true;
				const SegmentFields wanted = DescribeDeclaredFrom(a_state, a_declared, true, &unbuilt, 1, false, a_frame.parity);
				a_state.describingKey = false;
				if (wanted.graph) {
					for (std::size_t i = 0; i < clients.size(); ++i) {
						auto found = std::ranges::find_if(use.clients, [&](const KeyUse::Client& a_client) { return a_client.desc == clients[i]; });
						if (found == use.clients.end()) {
							use.clients.emplace_back().desc = clients[i];
							found = std::prev(use.clients.end());
						}
						const bool on = i >= RenderGraph::Frame::kSegmentClients || (wanted.clientsOn >> i & 1u);
						if (!on)
							continue;
						found->used = use.clock;
						const auto own = clients[i]->passRows;
						for (std::uint32_t w = 0; w < 4; ++w)
							for (std::uint64_t bits = own[w] & wanted.rows[w]; bits; bits &= bits - 1)
								found->rows[w * 64 + std::countr_zero(bits)] = use.clock;
					}
				}
			} else {
				use.last = {};
				// Outside the stage's frames a key changes only at a load, and only once the stage was described.
				if (!load || use.clients.empty())
					return;
			}
			// A client never described is unlisted, so it is present whole. Built in a reused key, as most frames keep nothing.
			thread_local BuildKey t_keep;
			BuildKey* const keep = &t_keep;
			keep->clients.clear();
			keep->all = false;
			keep->serial = 0;
			keep->frame = a_frame.frame;
			bool any = false;
			for (const auto& client : clients) {
				const auto found = std::ranges::find_if(use.clients, [&](const KeyUse::Client& a_client) { return a_client.desc == client; });
				if (found == use.clients.end()) {
					any = true;
					continue;
				}
				BuildKey::Client part{ .desc = client, .present = use.clock - found->used <= kKeyHold };
				if (part.present) {
					const auto own = client->passRows;
					for (std::uint32_t w = 0; w < 4; ++w)
						for (std::uint64_t bits = own[w]; bits; bits &= bits - 1) {
							const std::uint32_t r = w * 64 + static_cast<std::uint32_t>(std::countr_zero(bits));
							if (use.clock - found->rows[r] <= kKeyHold)
								part.rows[w] |= 1ull << (r % 64);
						}
					any = true;
				}
				keep->clients.push_back(part);
			}
			// A stage is never left with nothing to record.
			if (!any && !keep->clients.empty()) {
				keep->clients.front().present = true;
				keep->clients.front().rows = keep->clients.front().desc->passRows;
			}
			const auto epoch = EpochOfDeclared(a_declared);
			auto newest = a_state.host->StagedGeneration(epoch) ? a_state.stagedBuilds[a_declared].load(std::memory_order_acquire) : nullptr;
			if (!newest)
				newest = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire);
			const auto built = newest ? newest->key : nullptr;
			const auto next = a_state.nextKeys[a_declared].load(std::memory_order_acquire);
			// A build that fails is fatal, so a requested one that has not arrived is in flight.
			const bool inFlight = use.requestedSerial && (!built || built->serial < use.requestedSerial);
			const auto ask = AskForKey(
				built.get(), next.get(), *keep, clients, [&](const auto& a_client) { return newest && newest->snapshot->HoldsDesc(a_client); }, inFlight, load);
			if (ask != KeyAsk::None) {
				const char* const why = ask == KeyAsk::Wanted   ? "a frame wants passes the build left out" :
				                        ask == KeyAsk::FirstKey ? "the stage's first key" :
				                                                  "unused passes leave at a load";
				keep->serial = ++a_state.keySerial;
				const auto text = DiffKeys(built.get(), keep, clients);
				use.requestedSerial = keep->serial;
				use.requestedFrame = a_frame.frame;
				a_state.nextKeys[a_declared].store(std::make_shared<BuildKey>(*keep), std::memory_order_release);
				logger::info("[ORG] absent passes: the {} asks for a build at frame {} ({}): {}", info.names.label, a_frame.frame, why, text);
				RenderGraph::Builds::Ask({ .epochs = { epoch } }, fmt::format("frame anchors: the {}'s key: {}", info.names.label, why));
			} else if (!next || !KeyCovers(next.get(), keep, clients) || !KeyCovers(keep, next.get(), clients)) {
				// Passes unused for the hold leave with the stage's next build.
				keep->serial = ++a_state.keySerial;
				a_state.nextKeys[a_declared].store(std::make_shared<BuildKey>(*keep), std::memory_order_release);
			}
		}

		void UpdateStagesOpen(State& a_state)
		{
			a_state.stagesOpen.store(std::ranges::any_of(a_state.stagedFrame, [](std::uint64_t a_frame) { return a_frame != 0; }), std::memory_order_release);
		}

		/** @brief Once the staging run's values are committed or dropped. */
		void CloseStagingWindow(State& a_state, std::uint32_t a_declared)
		{
			if (std::exchange(a_state.stagingWindow[a_declared], false))
				org::LatchBlock::CloseWrites(a_state.stagingRun[a_declared].lease);
		}

		/** @brief Empties a present stage's frame inputs for this slot. The GPU never reads the staging run, so nothing waits. */
		void OpenInputs(State& a_state, std::uint32_t a_declared, std::uint32_t a_slot)
		{
			auto& host = *a_state.host;
			const auto& built = a_state.frameBuilt[a_declared];
			a_state.stepTaps[a_declared].fill(0);
			a_state.stagedExecuted[a_declared].clear();
			a_state.stagedDone[a_declared].clear();
			a_state.stagedOwners[a_declared].reset();
			if (!built)
				return;
			ZoneScopedN("CS.Stage.OpenInputs");
			const auto staging = host.EpochStagingRun(EpochOfDeclared(a_declared), a_slot);
			CloseStagingWindow(a_state, a_declared);
			a_state.stagingRun[a_declared] = staging;
			org::LatchBlock::OpenWrites(staging.lease);
			a_state.stagingWindow[a_declared] = true;
			// Every gate reads closed until a tap opens it, so no gate needs a Close of its own.
			org::LatchBlock::ZeroStableRun(staging.lease);
			// A value whose submission never came would move onto a later frame's run.
			RenderGraph::RunSlotsRegistry::DropAll(staging);
			RenderGraph::RunGate::ClearOpenAll(staging);
		}

		/** @brief A stage's one commit: copies the staged values into the slot's copy and submits its ticket. Under the mutex. */
		RunResult SubmitSegment(State& a_state, std::uint32_t a_declared)
		{
			ZoneScopedN("CS.Anchors.Submit");
			const auto segment = static_cast<SegmentId>(a_declared);
			const auto& frame = Driver::Current();
			auto& host = *a_state.host;
			auto& runtime = RenderGraphRuntime::Get();
			const std::uint32_t epoch = EpochOfDeclared(a_declared);
			const auto recording = a_state.frameRecording[a_declared];
			const auto built = a_state.frameBuilt[a_declared];
			const auto staging = a_state.stagingRun[a_declared];
			const auto executed = std::exchange(a_state.stagedExecuted[a_declared], {});
			const auto done = std::exchange(a_state.stagedDone[a_declared], {});
			std::shared_ptr<const void> owners = std::exchange(a_state.stagedOwners[a_declared], nullptr);
			const auto mismatch = [&](Driver::TapError a_error, std::string_view a_what) {
				Driver::NoteTapError(a_error, segment, a_what);
				DropStaged(a_state, a_declared);
				return RunResult{ RunStatus::Idle };
			};
			if (!recording || !built)
				return mismatch(Driver::TapError::NotDeclared, "its commit came in a frame without a schedule for it");
			if (!host.EpochRecordingCurrent(*recording))
				return mismatch(Driver::TapError::LostToBuild, "a build of its graph attached after the frame's Begin; builds attach only at a frame boundary");
			if (!host.EpochRecordingVersionsCurrent(*recording, frame.slot))
				return mismatch(Driver::TapError::StaleRecording,
					fmt::format("slot {} of its graph published a new version after the frame's Begin; versions are published only at a frame boundary",
						host.EpochRecordingStaleVersion(*recording, frame.slot)));
			const auto expected = host.EpochCopyRun(epoch, frame.slot);
			bool submitted = false;
			try {
				struct SubmittingScope
				{
					std::atomic<bool>& flag;
					explicit SubmittingScope(std::atomic<bool>& a_flag) :
						flag(a_flag) { flag.store(true, std::memory_order_release); }
					~SubmittingScope() { flag.store(false, std::memory_order_release); }
				} submitting{ a_state.submittingStage };
				host.SetEpochCopy(epoch, frame.slot);
				submitted = runtime.ExecuteEpoch(declaredInfo[a_declared].segment, [&](org::RenderGraph&) {
					// The ticket is taken, so the copy's last run is done.
					const auto run = host.CurrentRun();
					if (!(run == expected))
						Driver::NoteTapError(Driver::TapError::SlotMismatch, segment,
							fmt::format("the run is lease {} copy {}, the slot's copy is lease {} copy {}", run.lease, run.copy, expected.lease, expected.copy));
					{
						ZoneScopedN("CS.Stage.CopyLatch");
						org::LatchBlock::CopyStableRun(staging.lease, run.lease);
					}
					{
						ZoneScopedN("CS.Stage.CopyGates");
						RenderGraph::RunGate::CopyOpenAll(staging, run);
					}
					{
						ZoneScopedN("CS.Stage.MoveSlots");
						RenderGraph::RunSlotsRegistry::MoveAll(staging, run);
						org::RunReadback::MoveStagingRun(staging, run);
					}
					host.UseEpochRecording(recording); }, std::move(owners));
			} catch (const std::exception& e) {
				RenderGraph::Fatal("frame segments", fmt::format("the {} could not be submitted: {}", declaredInfo[a_declared].names.label, e.what()));
			}
			a_state.stagedFrame[a_declared] = 0;
			CloseStagingWindow(a_state, a_declared);
			UpdateStagesOpen(a_state);
			if (!submitted) {
				// Sealed at present, so a busy copy is a pacing defect.
				RenderGraph::Fatal("frame segments", fmt::format("the {} found its frame slot's published copy busy at frame {} (slot {}) and would have "
																 "skipped the frame's work. A stage never skips: the copy's last run was neither sealed by a present nor done.",
														 declaredInfo[a_declared].names.label, frame.frame, frame.slot));
			}
			// Last, since these may register or refresh.
			for (const auto& completed : done)
				completed();
			for (const auto& [client, point] : executed)
				if (client->executed)
					client->executed(point);
			return { RunStatus::Ran };
		}

		RunResult TapDeclared(State& a_state, const Point& a_point, std::uint32_t a_declared, std::uint32_t a_step, const std::vector<RunClient>& a_clients);

		/** @brief The step a stage takes at its commit point: its last one. */
		std::uint32_t PointStep(std::uint32_t a_declared) { return declaredInfo[a_declared].stepCount - 1; }

		/** @brief Ends the stages before a_declared that are still open, as it opens. Their tickets go first, so its work follows theirs on
		*  the GPU. Under the mutex. */
		void EndEarlierStages(State& a_state, std::uint32_t a_declared)
		{
			const auto& frame = Driver::Current();
			for (std::uint32_t before = 0; before < a_declared; ++before)
				if (a_state.endedFrame[before] != frame.frame && frame.Segment(static_cast<SegmentId>(before)).declared)
					(void)TapDeclared(a_state, Point{}, before, PointStep(before), {});
		}

		/** @brief A stage's tap at one of its steps' hooks: clients stage their values into the slot's staging run. The last step's tap
		*  commits. Under the mutex. */
		RunResult TapDeclared(State& a_state, const Point& a_point, std::uint32_t a_declared, std::uint32_t a_step, const std::vector<RunClient>& a_clients)
		{
			ZoneScopedN("CS.Anchors.Tap");
			const auto segment = static_cast<SegmentId>(a_declared);
			const auto& info = declaredInfo[a_declared];
			const auto& step = info.steps[a_step];
			const char* tap = step.anchor != Anchor::Count ? kAnchorNames[IndexOf(step.anchor)] : "the segment's end point";
			const bool end = a_step + 1 == info.stepCount;
			const auto& frame = Driver::Current();
			const SegmentFields& fields = frame.Segment(segment);
			if (!fields.declared) {
				Driver::NoteTapError(Driver::TapError::NotDeclared, segment, fmt::format("the {} tap fired", tap));
				return { RunStatus::Idle };
			}
			if (a_state.stagedFrame[a_declared] != frame.frame)
				EndEarlierStages(a_state, a_declared);
			if (!fields.graph) {
				// No schedule for this slot yet. The end tap still ends the stage, so later windows open on time.
				if (end)
					a_state.endedFrame[a_declared] = frame.frame;
				return { RunStatus::Idle };
			}
			if (a_state.endedFrame[a_declared] == frame.frame) {
				Driver::NoteTapError(Driver::TapError::Repeated, segment, fmt::format("the {} tap fired after the segment's end tap", tap));
				return { RunStatus::Idle };
			}
			if (end && !Driver::NoteTap(segment, tap))
				return { RunStatus::Idle };
			// The stage has no work, so no ticket is submitted.
			if (end && a_state.stagedFrame[a_declared] != frame.frame) {
				a_state.endedFrame[a_declared] = frame.frame;
				return { RunStatus::Idle };
			}
			auto& host = *a_state.host;
			const std::uint32_t epoch = EpochOfDeclared(a_declared);
			const auto built = a_state.frameBuilt[a_declared];
			if (!built || fields.graph != host.BuildGeneration(epoch)) {
				Driver::NoteTapError(Driver::TapError::LostToBuild, segment,
					fmt::format("a build of the segment's graph attached after the frame's Begin (schedule build {}, attached {})", fields.graph,
						host.BuildGeneration(epoch)));
				DropStaged(a_state, a_declared);
				if (end)
					a_state.endedFrame[a_declared] = frame.frame;
				return { RunStatus::Failed };
			}
			// Work the schedule only lags behind is left out. That is not a mismatch.
			const SegmentFields& wanted = a_state.frameWanted[a_declared];
			const bool comparable = wanted.graph == fields.graph;
			// This step's clients that are on in the schedule and have work.
			std::array<std::uint32_t, RenderGraph::Frame::kSegmentClients> committed;
			std::uint32_t committedCount = 0;
			const std::uint32_t local = a_state.stepTaps[a_declared][a_step]++;
			const std::uint32_t instance = step.firstInstance + local;
			const auto& clients = SegmentClients(*built, a_declared);
			const auto& clientSteps = built->segmentClientSteps[a_declared];
			for (std::size_t i = 0; i < clients.size(); ++i) {
				if (!(clientSteps[i] >> a_step & 1u))
					continue;
				const auto found = std::ranges::find_if(a_clients, [&](const RunClient& a_client) { return SameClient(clients[i], a_client.desc); });
				const bool active = found != a_clients.end();
				const bool on = i < RenderGraph::Frame::kSegmentClients && (fields.clientsOn >> i & 1u);
				if (!on) {
					if (active && !(comparable && i < RenderGraph::Frame::kSegmentClients && (wanted.clientsOn >> i & 1u)))
						Driver::NoteTapError(Driver::TapError::NotInDescription, segment,
							fmt::format("{} had work at the {} tap, and the schedule has it off", clients[i]->id, tap));
					continue;
				}
				if (!active)
					continue;
				// The k-th tap of the step writes instance k.
				const std::uint32_t declaredInstances = clients[i]->maxInstances > 1 ? fields.instances[i] : clients[i]->repeats ? UINT32_MAX :
				                                                                                                                   1u;
				const bool inRange = clients[i]->maxInstances <= 1 || local < StepInstances(step, *clients[i]).second;
				if (instance >= declaredInstances || !inRange) {
					if (!(clients[i]->maxInstances > 1 && comparable && instance < wanted.instances[i]))
						Driver::NoteTapError(Driver::TapError::InstanceNotDeclared, segment,
							fmt::format("{} at the {} tap, instance {} of {} declared", clients[i]->id, tap, instance, declaredInstances));
					continue;
				}
				committed[committedCount++] = static_cast<std::uint32_t>(i);
			}
			// The ticket is prepared now if it is not ready: the copy may have been named only at the frame's start.
			if (a_state.stagedFrame[a_declared] != frame.frame)
				a_state.host->HurryEpoch(EpochOfDeclared(a_declared));
			a_state.stagedFrame[a_declared] = frame.frame;
			UpdateStagesOpen(a_state);
			{
				const StagingScope scope{ a_state, a_declared };
				if (StepUsesSharedConstants(*built, a_declared, a_step)) {
					ZoneScopedN("CS.Anchors.SharedConstants");
					SharedConstants::Commit(segment, a_step);
				}
				a_state.tapInstance = instance;
				a_state.commitStage = a_declared;
				for (std::uint32_t k = 0; k < committedCount; ++k) {
					const ClientDesc& client = *clients[committed[k]];
					ZoneScopedN("CS.Anchors.ClientCommit");
					ZoneText(client.id.data(), client.id.size());
					if (client.commit)
						client.commit(a_point);
				}
				a_state.tapInstance = 0;
				a_state.commitStage = kDeclared;
			}
			// The work is done (executed) only with the stage's commit.
			for (std::uint32_t k = 0; k < committedCount; ++k) {
				const auto& client = clients[committed[k]];
				if (client->executed)
					a_state.stagedExecuted[a_declared].emplace_back(client, a_point);
			}
			RunResult result{ RunStatus::Ran };
			if (end) {
				a_state.endedFrame[a_declared] = frame.frame;
				result = SubmitSegment(a_state, a_declared);
			}
			result.committed = committedCount > 0;
			return result;
		}

		std::uint32_t TapStepAt(const State& a_state, std::uint32_t a_declared, Anchor a_anchor)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor == a_anchor && StepTakesTaps(a_state, a_declared, k))
					return k;
			return kMaxSteps;
		}

		/** @brief Whether a step of an open stage takes a tap of a_anchor now. */
		bool AnyStepOpen(const State& a_state, Anchor a_anchor)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (WindowOpen(a_state, d) && TapStepAt(a_state, d, a_anchor) < kMaxSteps)
					return true;
			return false;
		}
	}

	namespace detail
	{
		SegmentFields DescribeDeclaredFrom(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, const StageBuilt* a_built, std::uint64_t a_graph,
			bool a_keyed, std::uint32_t a_parity)
		{
			SegmentFields fields;
			fields.declared = a_declaredByKind;
			// Nothing is known before the first build.
			if (!a_declaredByKind || !a_state.host || !a_built)
				return fields;
			fields.graph = a_graph;
			const auto& clients = SegmentClients(*a_built->snapshot, a_declared);
			// A stage with no client has nothing to record.
			if (clients.empty()) {
				fields.graph = 0;
				return fields;
			}
			fields.clients = static_cast<std::uint32_t>(clients.size());
			a_state.describingParity = a_parity;
			for (const auto& client : clients) {
				auto rows = client->passRows;
				if (client->rows) {
					rows = {};
					a_state.describingAgainst = a_built->key.get();
					a_state.describingClient = client.get();
					client->rows(rows);
					a_state.describingAgainst = nullptr;
					a_state.describingClient = nullptr;
				}
				for (std::size_t w = 0; w < rows.size(); ++w)
					fields.rows[w] |= rows[w];
			}
			const auto& info = declaredInfo[a_declared];
			for (std::size_t i = 0; i < clients.size() && i < RenderGraph::Frame::kSegmentClients; ++i) {
				if (!clients[i]->declared || clients[i]->declared())
					fields.clientsOn |= std::uint64_t{ 1 } << i;
				if (clients[i]->maxInstances > 1)
					fields.instances[i] = static_cast<std::uint8_t>(std::min<std::uint32_t>(
						{ clients[i]->instances ? clients[i]->instances() : 1u, clients[i]->maxInstances, 255u }));
			}
			if (a_keyed)
				CutToKey(fields, a_built->key.get(), clients);
			// A kept recording binds the revisions its passes depend on beyond their bindings.
			Util::Fnv1a hash;
			std::uint32_t untold = 0;
			for (const auto& weak : a_built->passes) {
				const auto pass = weak.lock();
				std::uint64_t revision = 0;
				if (!pass || !pass->RevisionHash(revision)) {
					++untold;
					continue;
				}
				hash.Mix(revision);
			}
			fields.passes = hash.Value();
			static std::array<std::uint64_t, kDeclared> logged{};
			if (untold && logged[a_declared] != fields.graph) {
				logged[a_declared] = fields.graph;
				logger::warn("[ORG] frame segments: {} of the {}'s passes recorded ahead give no revision; a change they depend on is not seen", untold,
					info.names.label);
			}
			return fields;
		}

		/**
		* @brief The segment recording for a_fields, kept or newly requested from the host's thread. Never waits. A failed one stops the game.
		* a_versions names the versions it binds, which may be pending. Render owner.
		*/
		std::shared_ptr<SegmentRecording> RequestDeclared(State& a_state, std::uint32_t a_declared, const SegmentFields& a_fields, std::uint32_t a_slot,
			std::uint64_t a_frame, std::string_view a_why, bool* a_asked, const RecordVersions& a_versions)
		{
			if (a_asked)
				*a_asked = false;
			if (static_cast<bool>(a_versions.versions) != (a_versions.serial != 0))
				RenderGraph::Fatal("frame segments", fmt::format("{} was asked for named versions without a serial, or a serial without versions",
														 declaredInfo[a_declared].names.label));
			auto& recordings = a_state.declaredRecordings[a_declared];
			SegmentKey key{ a_slot, a_versions.serial, a_fields };
			const auto hash = SegmentRecordings::Cache::HashOf(key);
			// The versions current when it was made were replaced since.
			const auto replaced = [&](const SegmentRecordings::Cache::Status& a_status) {
				// Out of date: the schedule keeps it until the new recording is ready.
				return (a_versions.serial == 0 && !a_state.host->EpochRecordingVersionsCurrent(*a_status.recordings.front(), a_slot)) ||
				       OutOfDate(*a_state.host, *a_status.recordings.front(), a_slot);
			};
			const auto describe = [&] {
				return fmt::format("the {} (graph build {}, clients on {:#x} of {}, pass revisions {:#x}, frame slot {})",
					declaredInfo[a_declared].names.label, a_fields.graph, a_fields.clientsOn, a_fields.clients, a_fields.passes, a_slot);
			};
			if (auto kept = recordings.cache.Find(key, a_frame, replaced, describe))
				return kept;
			std::string reason = recordings.any ? RenderGraph::Frame::DiffFields(recordings.last, a_fields) : std::string("the first description");
			if (reason.empty()) {
				// Recorded for another slot or other versions already, or a build dropped its recording.
				const bool other = recordings.cache.AnyOf([&](const SegmentRecording& a_entry) { return a_entry.hash == hash && a_entry.key.slot != a_slot; });
				const bool otherVersions = recordings.cache.AnyOf([&](const SegmentRecording& a_entry) {
					return a_entry.hash == hash && a_entry.key.slot == a_slot && a_entry.key.versionsSerial != a_versions.serial;
				});
				reason = other         ? fmt::format("the same description, for slot {}", a_slot) :
				         otherVersions ? fmt::format("the same description, for named versions {}", a_versions.serial) :
				                         std::string("the same description, a build dropped its last recording");
			}
			recordings.last = a_fields;
			recordings.any = true;
			// The cache drops recordings of an older build, which keep its graph and alias pools alive, tens of MB each. The staged build's stay.
			const auto epoch = EpochOfDeclared(a_declared);
			auto entry = recordings.cache.Add(*a_state.host, epoch, std::move(key), a_frame);
			if (a_asked)
				*a_asked = true;
			Driver::NoteRecording(static_cast<SegmentId>(a_declared), a_frame, fmt::format("{}{}", reason, a_why));
			auto data = std::make_shared<SegmentHostData>();
			data->segment = a_declared;
			data->fields = a_fields;
			data->versions = a_versions.versions;
			data->versionsSerial = a_versions.serial;
			// A refused post (async epochs off) settles the entry with an error, which stops the game when it is asked for again.
			(void)recordings.cache.Post(*a_state.host, entry, epoch, { std::move(data) }, a_fields.graph, a_slot,
				fmt::format("the {} (slot {})", declaredInfo[a_declared].names.label, a_slot));
			return entry;
		}

		/** @brief Drops what a stage's taps staged this frame. */
		void DropStaged(State& a_state, std::uint32_t a_declared)
		{
			a_state.stagedFrame[a_declared] = 0;
			CloseStagingWindow(a_state, a_declared);
			a_state.stagedExecuted[a_declared].clear();
			a_state.stagedDone[a_declared].clear();
			a_state.stagedOwners[a_declared].reset();
			UpdateStagesOpen(a_state);
		}

		bool WindowOpen(const State& a_state, std::uint32_t a_declared)
		{
			const auto& frame = Driver::Current();
			const auto& fields = frame.Segment(static_cast<SegmentId>(a_declared));
			if (!fields.declared || !fields.graph || a_state.endedFrame[a_declared] == frame.frame)
				return false;
			if (a_state.stagedFrame[a_declared] == frame.frame)
				return true;
			// An earlier stage that staged nothing does not hold this one back: this stage's first tap ends it.
			const bool last = declaredInfo[a_declared].opensLast;
			for (std::uint32_t before = 0; before < a_declared; ++before)
				if (frame.Segment(static_cast<SegmentId>(before)).declared && a_state.endedFrame[before] != frame.frame &&
					(last || a_state.stagedFrame[before] == frame.frame))
					return false;
			return true;
		}

		/** @brief Whether a step takes its anchor's taps now: an untilLater step until a later step taps, a nextWhenFull step until it is full. */
		bool StepTakesTaps(const State& a_state, std::uint32_t a_declared, std::uint32_t a_step)
		{
			const auto& info = declaredInfo[a_declared];
			const auto& step = info.steps[a_step];
			if (ClosedSteps(a_state, a_declared) >> a_step & 1u)
				return false;
			if (a_state.stagedFrame[a_declared] != RenderGraph::FrameClock::BeginFrame())
				return true;
			if (step.nextWhenFull && a_state.stepTaps[a_declared][a_step] >= step.instanceCount)
				return false;
			if (!step.untilLater)
				return true;
			for (std::uint32_t k = a_step + 1; k < info.stepCount; ++k)
				if (a_state.stepTaps[a_declared][k])
					return false;
			return true;
		}

		bool WorldStepsEnded(const State& a_state, std::uint32_t a_declared)
		{
			return Driver::Current().DrawsWorld() && a_state.worldEndedFrame[a_declared] == Driver::Current().frame;
		}

		/** @brief The stage's world steps, once they take no more taps this frame. */
		StepMask ClosedSteps(const State& a_state, std::uint32_t a_declared)
		{
			const std::uint32_t world = declaredInfo[a_declared].worldSteps;
			if (!world || (Driver::Current().DrawsWorld() && a_state.worldEndedFrame[a_declared] != Driver::Current().frame))
				return 0;
			return (StepMask{ 1 } << world) - 1;
		}
	}

	void EndWorldSteps(RenderGraph::Frame::SegmentId a_segment)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return;
		auto lock = Guard();
		const auto d = static_cast<std::uint32_t>(a_segment);
		if (d < kDeclared && declaredInfo[d].worldSteps)
			state.worldEndedFrame[d] = Driver::Current().frame;
	}

	void EndStagesBefore(RenderGraph::Frame::SegmentId a_segment)
	{
		if (!Anchors().host || !IsRenderOwner())
			return;
		for (std::uint32_t d = 0; d < static_cast<std::uint32_t>(a_segment); ++d)
			(void)TapPoint(static_cast<SegmentId>(d));
	}

	bool WorldStepsOpen(RenderGraph::Frame::SegmentId a_segment)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return false;
		auto lock = Guard();
		const auto d = static_cast<std::uint32_t>(a_segment);
		return d < kDeclared && declaredInfo[d].worldSteps && WindowOpen(state, d) && !ClosedSteps(state, d);
	}

	bool InRun()
	{
		return t_runDepth != 0;
	}

	void BeforeGpuWork(const char* a_why, std::uint32_t a_segment)
	{
		auto& state = Anchors();
		// Their work goes to the GPU first, also when their usual commit points did not come.
		if (a_segment != UINT32_MAX)
			EndStagesBefore(static_cast<SegmentId>(Table::CsStagesBefore(static_cast<Segment>(a_segment))));
		// While a stage holds its ticket, other GPU work submitted now runs ahead of the stage's work.
		if (state.stagesOpen.load(std::memory_order_acquire) && IsRenderOwner()) {
			auto lock = Guard();
			bool own = false;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				own = own || (state.stagedFrame[d] && a_segment == static_cast<std::uint32_t>(declaredInfo[d].segment));
			if (!own && !state.submittingStage.load(std::memory_order_relaxed) && ++state.insideHeldLines <= 32) {
				std::string held;
				for (std::uint32_t d = 0; d < kDeclared; ++d)
					if (state.stagedFrame[d])
						held += fmt::format("{}{}", held.empty() ? "" : ", ", declaredInfo[d].names.label);
				logger::warn("[ORG] frame segments: {}{} was submitted between the first tap and the commit of the {}; it runs ahead of the stage's work (frame {})", a_why,
					a_segment != UINT32_MAX ? fmt::format(" (epoch {})", a_segment) : std::string(), held, RenderGraph::FrameClock::BeginFrame());
			}
		}
	}

	std::uint32_t TapInstance()
	{
		return Anchors().tapInstance;
	}

	void HoldForRun(std::shared_ptr<const void> a_owner)
	{
		if (!a_owner)
			return;
		auto& state = Anchors();
		if (state.commitStage >= kDeclared)
			RenderGraph::Fatal("frame segments", "a run's owners were handed over outside a commit at a stage's tap, so no submission would hold them");
		auto& owners = state.stagedOwners[state.commitStage];
		if (!owners)
			owners = org::host::ResourceCleanup(*state.host)->Make<std::vector<std::shared_ptr<const void>>>();
		owners->push_back(std::move(a_owner));
	}

	void AfterSubmit(std::function<void()> a_done)
	{
		auto& state = Anchors();
		if (state.commitStage >= kDeclared)
			RenderGraph::Fatal("frame segments", "work was to be counted done outside a commit at a stage's tap, so no submission would complete it");
		state.stagedDone[state.commitStage].push_back(std::move(a_done));
	}

	void DropKeptRecordings(Anchor a_anchor, std::string_view a_why)
	{
		auto lock = Guard();
		auto& state = Anchors();
		const std::uint32_t index = IndexOf(a_anchor);
		if (index >= kAnchors)
			return;
		std::size_t dropped = 0;
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!(Table::WholeAnchors(d) >> index & 1u))
				continue;
			// A frame slot's schedule holds its own reference, so the recordings a frame runs on stay.
			auto& recordings = state.declaredRecordings[d];
			dropped += recordings.cache.EraseIf([&](const SegmentRecording& a_kept) { return a_kept.LockedStatus().settled; });
		}
		if (dropped)
			logger::info("[ORG] frame segments: dropped {} kept recordings of the stages that hold the {} anchor ({})", dropped, kAnchorNames[index], a_why);
	}

	std::uint32_t FirstGraphInstance(Anchor a_anchor)
	{
		const auto d = DeclaredOfAnchor(IndexOf(a_anchor));
		if (d >= kDeclared)
			RenderGraph::Fatal("frame anchors", fmt::format("no stage holds the {} anchor alone", Name(a_anchor)));
		return declaredInfo[d].steps[StepAt(d, a_anchor)].firstInstance;
	}

	bool StageInputs(std::string_view a_id, const std::function<void()>& a_write)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return false;
		auto lock = Guard();
		auto* client = FindClient(state, a_id);
		if (!client)
			return false;
		const auto& frame = Driver::Current();
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!ClientHolds(*client, d) || !WindowOpen(state, d))
				continue;
			if (const auto closed = ClosedSteps(state, d); closed && !(client->steps[d] & ~closed))
				continue;
			const auto& built = state.frameBuilt[d];
			if (!built)
				continue;
			const auto& clients = SegmentClients(*built, d);
			const auto i = static_cast<std::size_t>(std::ranges::find_if(clients, [&](const auto& a_client) { return SameClient(a_client, client->desc); }) - clients.begin());
			// A client's passes do work only when it is on in the frame's schedule.
			if (i >= clients.size() || i >= RenderGraph::Frame::kSegmentClients || !(frame.Segment(static_cast<SegmentId>(d)).clientsOn >> i & 1u))
				continue;
			// The window was open, so the earlier stages staged nothing: ending them submits nothing.
			if (state.stagedFrame[d] != frame.frame) {
				EndEarlierStages(state, d);
				state.host->HurryEpoch(EpochOfDeclared(d));
			}
			const StagingScope scope{ state, d };
			state.stagedFrame[d] = frame.frame;
			UpdateStagesOpen(state);
			const auto outer = std::exchange(state.commitStage, d);
			a_write();
			state.commitStage = outer;
			return true;
		}
		return false;
	}

	std::int32_t StagePlace(std::span<const std::string_view> a_ids)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return -1;
		auto lock = Guard();
		std::array<const std::array<StepMask, kDeclared>*, 8> namedSteps{};
		const std::size_t idCount = a_ids.size();
		if (idCount > namedSteps.size())
			RenderGraph::Fatal("frame anchors", fmt::format("StagePlace takes at most {} places, not {}", namedSteps.size(), idCount));
		for (std::size_t i = 0; i < idCount; ++i)
			namedSteps[i] = &NamedSteps(a_ids[i]);
		const auto named = [&](std::uint32_t a_declared, std::uint32_t a_step) -> std::int32_t {
			for (std::size_t i = 0; i < idCount; ++i)
				if ((*namedSteps[i])[a_declared] >> a_step & 1u)
					return static_cast<std::int32_t>(i);
			return -1;
		};
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!WindowOpen(state, d))
				continue;
			const auto& info = declaredInfo[d];
			// -1: none yet.
			std::int32_t last = -1;
			if (state.stagedFrame[d] == RenderGraph::FrameClock::BeginFrame())
				for (std::uint32_t k = 0; k < info.stepCount; ++k)
					if (state.stepTaps[d][k])
						last = static_cast<std::int32_t>(k);
			std::int32_t first = -1, chosen = -1;
			const auto closed = ClosedSteps(state, d);
			for (std::uint32_t k = 0; k < info.stepCount; ++k) {
				if (closed >> k & 1u)
					continue;
				const auto id = named(d, k);
				if (id < 0)
					continue;
				if (first < 0)
					first = id;
				if (static_cast<std::int32_t>(k) <= last + 1)
					chosen = id;
			}
			if (first >= 0)
				return chosen >= 0 ? chosen : first;
		}
		return -1;
	}

	RunResult TapPoint(RenderGraph::Frame::SegmentId a_segment)
	{
		const RunDepthScope depth;
		auto& state = Anchors();
		if (!state.host)
			return { RunStatus::Idle };
		auto lock = Guard();
		if (!IsRenderOwner() || !RenderGraphRuntime::Get().IsActive())
			return { RunStatus::Refused };
		const auto d = static_cast<std::uint32_t>(a_segment);
		if (d >= kDeclared)
			return { RunStatus::Idle };
		// An absent segment ends here too, so the later windows open.
		const auto& fields = Driver::Current().Segment(a_segment);
		const bool absent = fields.declared && !fields.graph && state.endedFrame[d] != RenderGraph::FrameClock::BeginFrame();
		if (!absent && !WindowOpen(state, d))
			return { RunStatus::Idle };
		return TapDeclared(state, Point{}, d, PointStep(d), {});
	}

	bool DescribingKey()
	{
		return Anchors().describingKey;
	}

	std::uint32_t DescribedParity()
	{
		return Anchors().describingParity;
	}

	std::optional<bool> DescribedBuildHasRow(std::uint32_t a_row)
	{
		const auto& state = Anchors();
		if (state.describingKey || !state.describingClient || !state.describingAgainst || state.describingAgainst->all || a_row >= 256)
			return std::nullopt;
		const auto [present, rows] = KeyPart(state.describingAgainst, *state.describingClient);
		return present && (rows[a_row / 64] >> (a_row % 64) & 1u) != 0;
	}

	std::vector<std::uint32_t> SegmentEpochs()
	{
		std::vector<std::uint32_t> epochs;
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			epochs.push_back(EpochOfDeclared(d));
		return epochs;
	}

	void BeginFrame(RenderGraph::Frame::Description& a_frame)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return;
		auto lock = Guard();
		if (!RenderGraphRuntime::Get().IsActive())
			return;
		// The driver counts these.
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.stagedFrame[d] && state.stagedFrame[d] != a_frame.frame) {
				if (!Driver::LoadStartedLastFrame())
					logger::warn("[ORG] frame segments: the {} staged values that its commit never took by the frame's end; they are dropped",
						declaredInfo[d].names.label);
				DropStaged(state, d);
			}
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			state.frameRecording[d].reset();
			state.frameBuilt[d].reset();
			state.frameWanted[d] = {};
			const bool inRecipe = a_frame.Holds(static_cast<SegmentId>(d));
			ZoneScopedN("CS.Anchors.Schedule");
			a_frame.segments[d] = Schedule(state, d, inRecipe, a_frame);
			if (state.frameRecording[d])
				OpenInputs(state, d, a_frame.slot);
		}
		DropRetired(state);
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			ZoneScopedN("CS.Anchors.UpdateKey");
			UpdateKey(state, d, a_frame.Holds(static_cast<SegmentId>(d)), a_frame);
		}
	}

	namespace
	{
		/** @brief Run, or with an id Tap. */
		RunResult RunClients(Anchor a_anchor, std::string_view a_id)
		{
			const RunDepthScope depth;
			auto& state = Anchors();
			if (!state.host)
				return { RunStatus::Idle };
			// A claim takes the same mutex, so ownership cannot move in the middle of this run.
			auto lock = Guard();
			if (!IsRenderOwner() || !RenderGraphRuntime::Get().IsActive())
				return { RunStatus::Refused };
			const Client* named = a_id.empty() ? nullptr : FindClient(state, a_id);
			if (named && !named->desc->passes.empty())
				a_anchor = named->desc->passes.front().anchor;
			const std::uint32_t index = IndexOf(a_anchor);
			if (index >= kAnchors)
				return { RunStatus::Idle };
			const Point point{ .anchor = a_anchor };
			const auto whole = DeclaredOfAnchor(index);
			// A client registered after the build waits for the next build.
			std::vector<RunClient> clients;
			for (const auto i : state.anchorClients[index]) {
				const auto& client = state.clients[i];
				if (&client == named || ((!named || whole < kDeclared) && (!client.desc->active || client.desc->active())))
					clients.push_back({ client.desc, client.steps });
			}
			// An anchor a segment holds wholly is one of its taps whenever it fires.
			if (whole < kDeclared) {
				const auto step = TapStepAt(state, whole, a_anchor);
				if (step >= kMaxSteps) {
					Driver::NoteTapError(Driver::TapError::Repeated, static_cast<SegmentId>(whole), fmt::format("the {} tap fired after its steps took their last tap", kAnchorNames[index]));
					return { RunStatus::Idle };
				}
				return TapDeclared(state, point, whole, step, clients);
			}
			// At a shared anchor, clients a segment names commit into it while its window is open.
			if (clients.empty())
				return { RunStatus::Idle };
			RunResult tapped{ RunStatus::Idle };
			if (AnyStepOpen(state, a_anchor)) {
				// Two segments can be open at once: a stage whose commit point has not come yet, and the post stage after it.
				for (std::uint32_t declared = 0; declared < kDeclared; ++declared) {
					const auto first = StepAt(declared, a_anchor);
					if (first == kMaxSteps || !WindowOpen(state, declared))
						continue;
					const auto& built = state.frameBuilt[declared];
					for (std::uint32_t k = first; k < declaredInfo[declared].stepCount; ++k) {
						const auto& stepInfo = declaredInfo[declared].steps[k];
						if (stepInfo.anchor != a_anchor || !StepTakesTaps(state, declared, k))
							continue;
						std::vector<RunClient> stepMembers;
						std::erase_if(clients, [&](const RunClient& a_client) {
							const auto* held = built && (a_client.steps[declared] >> k & 1u) ? built->ClientOf(*a_client.desc) : nullptr;
							const bool member = held && SameClient(*held, a_client.desc);
							if (member)
								stepMembers.push_back(a_client);
							return member;
						});
						const bool again = state.stagedFrame[declared] == RenderGraph::FrameClock::BeginFrame() && state.stepTaps[declared][k] > 0 &&
						                   std::ranges::any_of(stepMembers, [](const RunClient& a_client) {
											   return !a_client.desc->repeats && a_client.desc->maxInstances <= 1;
										   });
						if (again) {
							Driver::NoteTapError(Driver::TapError::Repeated, static_cast<RenderGraph::Frame::SegmentId>(declared), fmt::format("the {} step ran again in one segment run", kAnchorNames[index]));
							break;
						}
						if (!stepMembers.empty()) {
							const auto result = TapDeclared(state, point, declared, k, stepMembers);
							const bool committed = tapped.committed || result.committed;
							if (tapped.status == RunStatus::Idle || !result)
								tapped = result;
							tapped.committed = committed;
						}
					}
				}
				if (clients.empty())
					return tapped;
			}
			// Anchors have no epochs of their own, so work left here is a mismatch.
			std::string ids;
			for (const auto& client : clients)
				ids += (ids.empty() ? "" : ",") + client.desc->id;
			Driver::NoteTapError(Driver::TapError::OwnEpoch, SegmentId::Count,
				fmt::format("the {} anchor had work outside every stage's step (clients [{}]); no stage of the frame has a place for it", kAnchorNames[index], ids));
			return tapped;
		}
	}

	RunResult Run(Anchor a_anchor)
	{
		ZoneScopedN("CS.FrameAnchors.Run");
		return RunClients(a_anchor, {});
	}

	RunResult Tap(std::string_view a_id)
	{
		ZoneScopedN("CS.FrameAnchors.Tap");
		return RunClients(Anchor::Count, a_id);
	}

	void PrimeStages(std::string_view a_caller)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return;
		auto lock = Guard();
		if (!RenderGraphRuntime::Get().IsActive())
			return;
		// The session's first frames are a Bink movie's, then the main menu's: the UI stage is ready before them.
		const auto ui = static_cast<std::uint32_t>(RenderGraph::Frame::SegmentId::Ui);
		if (state.host->StagedGeneration(EpochOfDeclared(ui)) != 0)
			return;
		const auto describe = [&](std::uint32_t a_parity) { return DescribeDeclared(state, ui, true, a_parity); };
		RenderGraph::Frame::SlotDescriptions<SegmentFields, decltype(describe)> wanted(describe);
		if (!wanted.Of(0).graph)
			return;
		// Not waited for: the first Begin whose slot finds its recording done installs it.
		for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s)
			(void)RequestDeclared(state, ui, wanted.Of(s), s, 0, fmt::format(" (the first frame's, at {})", a_caller));
		logger::info("[ORG] frame segments: the {}'s first schedule is asked for at {} for every frame slot (build {}); each slot switches it in when it is recorded",
			declaredInfo[ui].names.label, a_caller, wanted.Of(0).graph);
	}
}
