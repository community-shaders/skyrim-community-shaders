// Frame anchors: the stages' frame work. Each frame takes a schedule per stage at Begin. Taps stage the clients' values,
// and a stage's last tap commits them and submits its work. Also the runs at anchors and the stages' build keys.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/ResourceCleanupQueue.h>

#include "EngineZones.h"
#include "Globals.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Utils/Hash.h"
#include "Utils/Switches.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/EpochRecording.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/PassExecutionContext.h>
#include <Render/PreparedPass.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <source_location>
#include <typeindex>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		/** @brief A client with work at this run: an active one, whose commit runs. */
		struct RunClient
		{
			std::shared_ptr<const ClientDesc> desc;
			std::array<StepMask, kDeclared> steps{};  // Client::steps
			RenderGraph::TestSupport::GraphFrames::Counts* frames = nullptr;  // Client::frames
		};

		/** @brief How deep the calling thread is in Run (InRun). */
		thread_local std::uint32_t t_runDepth = 0;

		/** @brief Counts the calling thread into Run for the scope. */
		struct RunDepthScope
		{
			RunDepthScope() { ++t_runDepth; }
			~RunDepthScope() { --t_runDepth; }
			RunDepthScope(const RunDepthScope&) = delete;
			RunDepthScope& operator=(const RunDepthScope&) = delete;
		};

		/** @brief A lasting copy of a_text, since the census keeps pointers. Render owner. */
		const char* Interned(std::string a_text)
		{
			static std::set<std::string> texts;
			return texts.insert(std::move(a_text)).first->c_str();
		}

		/** @brief Turns off in a_fields what a_key leaves out of a_clients' passes. Nothing without a key, or with a key that has all. */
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

		/** @brief A declared segment's fields against its attached build. a_keyed cuts it to what the build's key has present. */
		SegmentFields DescribeDeclared(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, bool a_keyed = true)
		{
			if (!a_declaredByKind || !a_state.host)
				return DescribeDeclaredFrom(a_state, a_declared, a_declaredByKind, nullptr, nullptr, 0, nullptr, false);
			const auto key = a_state.declaredKeys[a_declared].load(std::memory_order_acquire);
			return DescribeDeclaredFrom(a_state, a_declared, a_declaredByKind, a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire),
				a_state.declaredPasses[a_declared].load(std::memory_order_acquire), a_state.host->BuildGeneration(EpochOfDeclared(a_declared)), key.get(), a_keyed);
		}

		/**
		* @brief The serial of the older revision whose named versions a_recording holds, or 0. Such a recording holds that
		* revision's whole version set through its host data, also the versions later revisions replaced. Render owner.
		*/
		std::uint64_t HeldOlderRevision(const std::shared_ptr<const org::EpochRecording>& a_recording)
		{
			const auto* data = a_recording && a_recording->revision ? a_recording->revision->Get<SegmentHostData>() : nullptr;
			if (!data || !data->versions)
				return 0;
			return data->versionsSerial != RenderGraph::Frame::Revision::Mark().revision ? data->versionsSerial : 0;
		}

		/**
		* @brief Names the clients whose clientsOn bits differ between two descriptions, as " (on: a, b; off: c)", or empty.
		* The bits follow the segment's clients in the published snapshot's order. Render owner.
		*/
		std::string ClientsTurned(const State& a_state, std::uint32_t a_declared, const SegmentFields& a_before, const SegmentFields& a_after)
		{
			const std::uint64_t changed = a_before.clientsOn ^ a_after.clientsOn;
			const auto built = a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire);
			if (!changed || !built)
				return {};
			const auto& clients = SegmentClients(*built, a_declared);
			std::string on, off;
			for (std::size_t i = 0; i < clients.size() && i < RenderGraph::Frame::kSegmentClients; ++i) {
				if (!(changed >> i & 1u))
					continue;
				auto& list = (a_after.clientsOn >> i & 1u) ? on : off;
				list += fmt::format("{}{} (bit {})", list.empty() ? "" : ", ", clients[i]->id, i);
			}
			return fmt::format(" (on: {}; off: {})", on.empty() ? "none" : on, off.empty() ? "none" : off);
		}

		/**
		* @brief A segment's schedule for this frame. A slot keeps its schedule until its recording of the new description is ready.
		* Nothing waits. Graph 0 in the result means the segment is absent this frame. Render owner.
		*/
		SegmentFields Schedule(State& a_state, std::uint32_t a_declared, bool a_world, const RenderGraph::Frame::Description& a_frame)
		{
			const auto segment = static_cast<SegmentId>(a_declared);
			auto& host = *a_state.host;
			const std::uint32_t slot = a_frame.slot;
			auto& active = a_state.schedule[a_declared][slot];
			auto& recordings = a_state.declaredRecordings[a_declared];
			// A schedule of an older build is gone. Builds attach only at a frame boundary, before this.
			if (active.recording && !host.EpochRecordingCurrent(*active.recording))
				active = {};
			// Versions change only with a frame revision, which installs every member stage's recordings for them. A
			// schedule that binds a replaced version had a slot published outside one: a tap error, and the slot has no schedule.
			if (active.recording && !host.EpochRecordingVersionsCurrent(*active.recording, slot)) {
				Driver::NoteTapError(Driver::TapError::StaleRecording, segment,
					fmt::format("slot {} of its graph took a version outside a frame revision; versions change only with a revision",
						host.EpochRecordingStaleVersion(*active.recording, slot)));
				active = {};
			}
			// A staged build switches in with a frame revision, recorded for every slot (Frame::Revision). Until then the slots keep the
			// attached build's schedule.
			const auto epoch = EpochOfDeclared(a_declared);
			const bool stillStaged = a_world && host.StagedGeneration(epoch) != 0;
			// The frame's description cut to the attached build's key, and the full one. Taps treat the difference as lagged work.
			// Described once: the cut to the key comes after the clients' rows, which see the key either way.
			a_state.frameWanted[a_declared] = DescribeDeclared(a_state, a_declared, a_world, false);
			SegmentFields wanted = a_state.frameWanted[a_declared];
			if (a_world && wanted.graph)
				if (const auto built = a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire)) {
					const auto key = a_state.declaredKeys[a_declared].load(std::memory_order_acquire);
					CutToKey(wanted, key.get(), SegmentClients(*built, a_declared));
				}
			// A stage outside its frame kinds still gets a first schedule recorded ahead for every slot.
			// After a kind switch its first frames may lag, but are never blank.
			if (!a_world && host.StagedGeneration(epoch) == 0) {
				const SegmentFields ahead = DescribeDeclared(a_state, a_declared, true);
				for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight && ahead.graph; ++s) {
					auto& kept = a_state.schedule[a_declared][s];
					if (kept.recording && host.EpochRecordingCurrent(*kept.recording) && host.EpochRecordingBackingsCurrent(*kept.recording, s) &&
						!HeldOlderRevision(kept.recording))
						continue;
					// Parity fields fit only the slots of this frame's parity.
					if (s % 2 != a_frame.parity)
						continue;
					const auto entry = RequestDeclared(a_state, a_declared, ahead, s, a_frame.frame, " (ahead, for the next frame of its kinds)");
					auto ready = recordings.cache.RecordingOf(*entry);
					if (ready && host.EpochRecordingCurrent(*ready) && host.EpochRecordingVersionsCurrent(*ready, s) && host.EpochRecordingBackingsCurrent(*ready, s))
						kept = { ahead, std::move(ready), a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire) };
				}
			}
			if (!wanted.declared)
				return wanted;
			if (!wanted.graph) {
				return wanted;
			}
			// A recording for an older revision's versions holds that revision's whole set, also versions replaced since. A stage
			// that was a member of that revision and not of the newer one keeps it. So it records again against the current
			// versions, and switches once that is ready.
			const std::uint64_t heldRevision = HeldOlderRevision(active.recording);
			// A recording that bound a backing that moved since (a relocation) keeps running: it holds the old backing. It records
			// again, and the slot switches once that is ready.
			const bool backingsMoved = active.recording && !host.EpochRecordingBackingsCurrent(*active.recording, slot);
			// While a build is staged the attached graph's bindings are frozen, so slots keep what they have.
			if (!(active.recording && active.fields == wanted && !heldRevision && !backingsMoved) && !stillStaged) {
				std::shared_ptr<SegmentRecording> entry;
				for (std::uint32_t ahead = 0; ahead < RenderGraphRuntime::kGameFramesInFlight; ++ahead) {
					auto requested = RequestDeclared(a_state, a_declared, wanted, (slot + ahead) % RenderGraphRuntime::kGameFramesInFlight, a_frame.frame, "");
					if (ahead == 0)
						entry = std::move(requested);
				}
				const auto hash = RenderGraph::Frame::FieldsHash(wanted);
				if (a_state.waitHash[a_declared] != hash) {
					a_state.waitHash[a_declared] = hash;
					a_state.waitFrame[a_declared] = a_frame.frame;
				}
				auto ready = recordings.cache.RecordingOf(*entry);
				if (ready && host.EpochRecordingCurrent(*ready) && host.EpochRecordingVersionsCurrent(*ready, slot) &&
					host.EpochRecordingBackingsCurrent(*ready, slot)) {
					const auto what = backingsMoved && active.fields == wanted ? std::string("recorded again after a relocation") :
					                  heldRevision && active.recording && active.fields == wanted ?
					                      fmt::format("recorded again off revision {}'s named versions", heldRevision) :
					                  active.recording ? RenderGraph::Frame::DiffFields(active.fields, wanted) + ClientsTurned(a_state, a_declared, active.fields, wanted) :
					                                     fmt::format("the slot's first schedule on build {}", wanted.graph);
					active = { wanted, std::move(ready), a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire) };
					Driver::NoteSwitch(segment, a_frame.frame, slot, a_frame.frame - a_state.waitFrame[a_declared], what);
					// The UI stage switches its other slots at this boundary too, once their recordings are ready.
					for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight && declaredInfo[a_declared].switchesEverySlot; ++s) {
						auto& other = a_state.schedule[a_declared][s];
						if (s == slot || (other.recording && other.fields == wanted))
							continue;
						const auto otherEntry = RequestDeclared(a_state, a_declared, wanted, s, a_frame.frame, "");
						auto otherReady = recordings.cache.RecordingOf(*otherEntry);
						if (otherReady && host.EpochRecordingCurrent(*otherReady) && host.EpochRecordingVersionsCurrent(*otherReady, s))
							other = { wanted, std::move(otherReady), active.built };
					}
				}
			}
			if (!active.recording) {
				wanted.graph = 0;
				return wanted;
			}
			a_state.frameRecording[a_declared] = active.recording;
			a_state.frameBuilt[a_declared] = active.built;
			// The slot's copy, named now: a stage that does not run every frame (shadow, first person) would otherwise find the ticket
			// prepared for another copy at its commit and wait while the host's thread prepares it again.
			host.SetEpochCopy(EpochOfDeclared(a_declared), slot);
			return active.fields;
		}

		/** @brief Seconds of a stage's own clock that a pass no frame wants stays present. */
		constexpr double kKeyHold = 10.0;

		/**
		* @brief A stage's key at Begin. Passes wanted within kKeyHold stay present. A steady scene asks for no build. Render owner.
		* A build is asked for when the key wants a pass the newest build lacks. Unused passes drop only at a load, a kind switch or after a provisional key.
		*/
		void UpdateKey(State& a_state, std::uint32_t a_declared, bool a_inRecipe, const RenderGraph::Frame::Description& a_frame, bool a_kindSwitch)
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
			const bool load = Driver::LoadStartedThisFrame();
			if (a_inRecipe) {
				const auto now = std::chrono::steady_clock::now();
				if (use.last != std::chrono::steady_clock::time_point{})
					use.clock += (std::min)(0.1, std::chrono::duration<double>(now - use.last).count());
				use.last = now;
				a_state.describingKey = true;
				const SegmentFields wanted = DescribeDeclaredFrom(a_state, a_declared, true, snapshot, nullptr, 1, nullptr, false);
				const SegmentFields other{};
				a_state.describingKey = false;
				if (wanted.graph) {
					for (std::size_t i = 0; i < clients.size(); ++i) {
						auto found = std::ranges::find_if(use.clients, [&](const KeyUse::Client& a_client) { return a_client.desc == clients[i]; });
						if (found == use.clients.end()) {
							use.clients.emplace_back().desc = clients[i];
							found = std::prev(use.clients.end());
						}
						const bool on = i >= RenderGraph::Frame::kSegmentClients || ((wanted.clientsOn | other.clientsOn) >> i & 1u);
						if (!on)
							continue;
						found->used = use.clock;
						const auto own = RowsOf(*clients[i]);
						for (std::uint32_t w = 0; w < 4; ++w)
							for (std::uint64_t bits = own[w] & (wanted.rows[w] | other.rows[w]); bits; bits &= bits - 1)
								found->rows[w * 64 + std::countr_zero(bits)] = use.clock;
					}
				}
			} else {
				use.last = {};
				// Outside the stage's frames a key changes only at a load or a kind switch, and only once the stage was described.
				if ((!load && !a_kindSwitch) || use.clients.empty())
					return;
			}
			// The key keeps what was wanted within the hold. A client never described is unlisted, so it is present whole.
			// Built in a reused key: most frames compare it and keep nothing. A copy is stored when it is.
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
					const auto own = RowsOf(*client);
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
			// A stage is never left with nothing to record: its first client stays.
			if (!any && !keep->clients.empty()) {
				keep->clients.front().present = true;
				keep->clients.front().rows = RowsOf(*keep->clients.front().desc);
			}
			const auto epoch = EpochOfDeclared(a_declared);
			const bool hasStaged = a_state.host->StagedGeneration(epoch) != 0 && a_state.stagedSnapshots[a_declared].load(std::memory_order_acquire);
			const auto built = hasStaged ? a_state.stagedKeys[a_declared].load(std::memory_order_acquire) : a_state.declaredKeys[a_declared].load(std::memory_order_acquire);
			const auto next = a_state.nextKeys[a_declared].load(std::memory_order_acquire);
			const auto equal = [&](const BuildKey* a_left, const BuildKey* a_right) {
				return a_left && a_right && KeyCovers(a_left, a_right, clients) && KeyCovers(a_right, a_left, clients);
			};
			const bool covered = KeyCovers(built.get(), keep, clients);
			const bool stale = !KeyCovers(keep, built.get(), clients);
			// A requested build that has not arrived is in flight. One that never came, after a failure, is asked for again.
			constexpr std::uint64_t kRequestFrames = 600;
			const bool inFlight = use.requestedSerial && (!built || built->serial < use.requestedSerial) && a_frame.frame - use.requestedFrame < kRequestFrames;
			const char* why = nullptr;
			if (!covered) {
				if (!(inFlight && next && KeyCovers(next.get(), keep, clients)))
					why = "a frame wants passes the build left out";
			} else if (stale) {
				const bool provisional = KeyProvisional(built.get(), clients);
				if ((provisional || load || a_kindSwitch) && !(inFlight && equal(next.get(), keep)))
					why = provisional ? (!built || built->all ? "the stage's first key" : "a client registered since the build") :
					      load        ? "unused passes leave at a load" :
					                    "unused passes leave at a frame-kind switch";
			}
			if (why) {
				keep->serial = ++a_state.keySerial;
				const auto text = DiffKeys(built.get(), keep, clients);
				use.requestedSerial = keep->serial;
				use.requestedFrame = a_frame.frame;
				a_state.nextKeys[a_declared].store(std::make_shared<BuildKey>(*keep), std::memory_order_release);
				logger::info("[ORG] absent passes: the {} asks for a build at frame {} ({}): {}", info.names.label, a_frame.frame, why, text);
				RenderGraph::Builds::Ask({ .epochs = { epoch } }, fmt::format("frame anchors: the {}'s key: {}", info.names.label, why));
			} else if (!equal(next.get(), keep)) {
				// Passes unused for the hold leave with the stage's next build, whatever asks for it.
				keep->serial = ++a_state.keySerial;
				a_state.nextKeys[a_declared].store(std::make_shared<BuildKey>(*keep), std::memory_order_release);
			}
		}

		void UpdateStagesOpen(State& a_state)
		{
			std::uint32_t mask = 0;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (a_state.stagedFrame[d] != 0)
					mask |= 1u << d;
			a_state.stagesOpenMask.store(mask, std::memory_order_release);
			a_state.stagesOpen.store(mask != 0, std::memory_order_release);
		}

		/** @brief Gives up the staging run's latch write window, once its values are committed or dropped. */
		void CloseStagingWindow(State& a_state, std::uint32_t a_declared)
		{
			if (std::exchange(a_state.stagingWindow[a_declared], false))
				org::LatchBlock::CloseWrites(a_state.stagingRun[a_declared].lease);
		}

		/** @brief Empties a present stage's frame inputs for this slot. Waits for nothing, since the GPU never reads the staging run. */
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
			// Every gate reads closed, its client's or not, unless a tap opens it: the zeroed regions hold no counts, and the open bits
			// of every gate opened at the lease are cleared. So no gate needs a Close of its own.
			org::LatchBlock::ZeroStableRun(staging.lease);
			// A value a commit stored when its submission never came (a tap error, a lost build) would move onto a later frame's run.
			RenderGraph::RunSlotsRegistry::DropAll(staging);
			RenderGraph::RunGate::ClearOpenAll(staging);
		}

		/** @brief A stage's one commit. Copies the staged values into the slot's copy and submits its ticket. Render owner, under the mutex. */
		RunResult SubmitSegment(State& a_state, std::uint32_t a_declared)
		{
			ZoneScopedN("CS.Anchors.Submit");
			const auto segment = static_cast<SegmentId>(a_declared);
			const auto& frame = Driver::Current();
			auto& host = *a_state.host;
			auto& runtime = RenderGraphRuntime::Get();
			const std::uint32_t epoch = EpochOfDeclared(a_declared);
			// The frame runs on the schedule it took at Begin. Nothing is described, recorded or waited for here.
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
#if !defined(CS_RELEASE_PROFILE)
			// CS_ORG_DROP_COMMIT_TEST=<n>: every nth stage commit is dropped as a mismatch drops one, with no tap error.
			static const std::uint64_t s_dropEvery = Switches::Number("CS_ORG_DROP_COMMIT_TEST", 0);
			static std::uint64_t s_commits = 0;
			if (s_dropEvery && ++s_commits % s_dropEvery == 0) {
				logger::info("[ORG] CS_ORG_DROP_COMMIT_TEST: the {}'s commit {} is dropped at frame {}", declaredInfo[a_declared].names.label, s_commits, frame.frame);
				DropStaged(a_state, a_declared);
				return { RunStatus::Idle };
			}
#endif
			const auto expected = host.EpochCopyRun(epoch, frame.slot);
			RenderGraphRuntime::EpochResult result = RenderGraphRuntime::EpochResult::Stopped;
			try {
				struct SubmittingScope
				{
					std::atomic<bool>& flag;
					explicit SubmittingScope(std::atomic<bool>& a_flag) :
						flag(a_flag) { flag.store(true, std::memory_order_release); }
					~SubmittingScope() { flag.store(false, std::memory_order_release); }
				} submitting{ a_state.submittingStage };
				host.SetEpochCopy(epoch, frame.slot);
				result = runtime.TryExecuteEpoch(declaredInfo[a_declared].segment, [&](org::RenderGraph&) {
					// Once the ticket is taken the copy's last run is done, and the staged values become this run's.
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
					host.UseEpochRecording(recording);
				}, std::move(owners));
			} catch (const std::exception& e) {
				RenderGraph::Fatal("frame segments", fmt::format("the {} could not be submitted: {}", declaredInfo[a_declared].names.label, e.what()));
			}
			// Submitted or not, the frame's inputs of the stage are spent.
			a_state.stagedFrame[a_declared] = 0;
			CloseStagingWindow(a_state, a_declared);
			UpdateStagesOpen(a_state);
			if (result == RenderGraphRuntime::EpochResult::Skipped) {
				// A stage runs once a frame on its slot's copy, sealed at present, so a busy copy is a pacing defect. Fatal in every build.
				RenderGraph::Fatal("frame segments", fmt::format("the {} found its frame slot's published copy busy at frame {} (slot {}) and would have "
															   "skipped the frame's work. A stage never skips: the copy's last run was neither sealed by a present nor done.",
														 declaredInfo[a_declared].names.label, frame.frame, frame.slot));
			}
			if (result != RenderGraphRuntime::EpochResult::Submitted)
				RenderGraph::Fatal("frame segments", fmt::format("the {} could not be submitted: the render graph is not active", declaredInfo[a_declared].names.label));
			const auto anchors = StepAnchorsOf(a_declared);
			bool late = false;
			for (std::uint32_t i = 0; i < kAnchors; ++i)
				late = late || ((anchors >> i & 1u) && kInfo[i].late);
			if (late && a_state.lateHook)
				runtime.AfterEmission(a_state.lateHook);
			if (SegmentUsesSharedConstants(*built, a_declared))
				SharedConstants::CheckAfterRun();
			PruneRetired(a_state);
			// Last, since these may register or refresh.
			for (const auto& completed : done)
				completed();
			for (const auto& [client, point] : executed)
				if (client->executed)
					client->executed(point);
			return { RunStatus::Ran };
		}

		RunResult TapDeclared(State& a_state, const Point& a_point, std::uint32_t a_declared, std::uint32_t a_step, const std::vector<RunClient>& a_clients);

		/**
		* @brief Ends the stages before a_declared that are still open because their commit point did not come, as a_declared opens.
		* Their tickets go first, in recipe order, so its work follows theirs on the GPU. Render owner, under the mutex.
		*/
		void EndEarlierStages(State& a_state, std::uint32_t a_declared)
		{
			const auto& frame = Driver::Current();
			for (std::uint32_t before = 0; before < a_declared; ++before) {
				if (a_state.endedFrame[before] == frame.frame || !a_state.declaredEpochs[before] || !frame.Segment(static_cast<SegmentId>(before)).declared)
					continue;
				if (a_state.stagedFrame[before] != frame.frame && !PointEnded(before))
					continue;
				for (std::uint32_t k = 0; k < declaredInfo[before].stepCount; ++k)
					if (declaredInfo[before].steps[k].point) {
						(void)TapDeclared(a_state, Point{}, before, k, {});
						break;
					}
			}
		}

		/**
		* @brief A stage's tap at one of its steps' hooks. Clients stage their values into the slot's staging run. No ticket is taken.
		* The last step's tap is the stage's commit. Render owner, under the mutex.
		*/
		RunResult TapDeclared(State& a_state, const Point& a_point, std::uint32_t a_declared, std::uint32_t a_step, const std::vector<RunClient>& a_clients)
		{
			ZoneScopedN("CS.Anchors.Tap");
			const auto segment = static_cast<SegmentId>(a_declared);
			const auto& info = declaredInfo[a_declared];
			const auto& step = info.steps[a_step];
			const char* tap = step.anchor != Anchor::Count ? kInfo[IndexOf(step.anchor)].name : "the segment's end point";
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
				// No schedule for this slot yet, so the stage is absent and draws nothing.
				// Its end tap still ends it, so later stages' windows open on time.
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
			// An end point with nothing staged this frame: the stage has no work, and no ticket is submitted.
			if (end && step.point && a_state.stagedFrame[a_declared] != frame.frame) {
				a_state.endedFrame[a_declared] = frame.frame;
				return { RunStatus::Idle };
			}
			auto& host = *a_state.host;
			const std::uint32_t epoch = EpochOfDeclared(a_declared);
			const auto built = a_state.frameBuilt[a_declared];
			// The frame runs on the build its schedule was recorded on. Builds attach only at a frame boundary, before Begin chose it.
			if (!built || fields.graph != host.BuildGeneration(epoch)) {
				Driver::NoteTapError(Driver::TapError::LostToBuild, segment,
					fmt::format("a build of the segment's graph attached after the frame's Begin (schedule build {}, attached {})", fields.graph,
						host.BuildGeneration(epoch)));
				DropStaged(a_state, a_declared);
				if (end)
					a_state.endedFrame[a_declared] = frame.frame;
				return { RunStatus::Failed };
			}
			const SegmentFields& held = fields;
			// When the schedule lags the frame's description, work the schedule has off is left out. That is not a mismatch.
			const SegmentFields& wanted = a_state.frameWanted[a_declared];
			const bool comparable = wanted.graph == held.graph;
			// This step's clients that are on in the schedule and have work, by index into the stage's clients, with their counts.
			// An active client the schedule turned off is a mismatch, unless the schedule only lags. Only the first kSegmentClients
			// can be on, so the list never overflows.
			struct Committed
			{
				std::uint32_t index = 0;
				RenderGraph::TestSupport::GraphFrames::Counts* frames = nullptr;
			};
			std::array<Committed, RenderGraph::Frame::kSegmentClients> committed;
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
				const bool on = i < RenderGraph::Frame::kSegmentClients && (held.clientsOn >> i & 1u);
				if (!on) {
					if (active) {
						// Work the frame's description has on lags while its build records: not drawn this frame.
						if (!(comparable && i < RenderGraph::Frame::kSegmentClients && (wanted.clientsOn >> i & 1u)))
							Driver::NoteTapError(Driver::TapError::NotInDescription, segment,
								fmt::format("{} had work at the {} tap, and the schedule has it off", clients[i]->id, tap));
					}
					continue;
				}
				if (!active)
					continue;
				// The k-th tap of the step writes instance k.
				const std::uint32_t declaredInstances = clients[i]->maxInstances > 1 ? held.instances[i] : clients[i]->repeats ? UINT32_MAX : 1u;
				const bool inRange = clients[i]->maxInstances <= 1 || local < StepInstances(step, *clients[i]).second;
				if (instance >= declaredInstances || !inRange) {
					if (!(clients[i]->maxInstances > 1 && comparable && instance < wanted.instances[i]))
						Driver::NoteTapError(Driver::TapError::InstanceNotDeclared, segment,
							fmt::format("{} at the {} tap, instance {} of {} declared", clients[i]->id, tap, instance, declaredInstances));
					continue;
				}
				committed[committedCount++] = { static_cast<std::uint32_t>(i), found->frames };
			}
			// The stage runs this frame: its ticket is prepared now if it is not ready, since a stage that skips frames had its copy
			// named at the frame's start (Schedule) and the host's thread may not have woken since.
			if (a_state.stagedFrame[a_declared] != frame.frame)
				a_state.host->HurryEpoch(EpochOfDeclared(a_declared));
			// Nothing on the GPU reads the staging run the commits write.
			a_state.stagedFrame[a_declared] = frame.frame;
			UpdateStagesOpen(a_state);
			{
				struct StagingScope
				{
					org::GraphHost& host;
					~StagingScope() { host.EndHeldRun(); }
				} scope{ host };
				host.UseRun(a_state.stagingRun[a_declared]);
				if (StepUsesSharedConstants(*built, a_declared, a_step)) {
					ZoneScopedN("CS.Anchors.SharedConstants");
					SharedConstants::Commit(segment, a_step);
				}
				a_state.tapInstance = instance;
				a_state.commitStage = a_declared;
				for (std::uint32_t k = 0; k < committedCount; ++k) {
					const ClientDesc& client = *clients[committed[k].index];
					ZoneScopedN("CS.Anchors.ClientCommit");
					ZoneText(client.id.data(), client.id.size());
					if (client.commit)
						client.commit(a_point);
					RenderGraph::TestSupport::GraphFrames::NoteGraph(committed[k].frames, frame.frame);
				}
				a_state.tapInstance = 0;
				a_state.commitStage = kDeclared;
			}
			// The values reach the GPU with the stage's commit, before later work reads them. Only then is the work done (executed).
			for (std::uint32_t k = 0; k < committedCount; ++k) {
				const auto& client = clients[committed[k].index];
				if (client->executed)
					a_state.stagedExecuted[a_declared].emplace_back(client, a_point);
				if (client->tapped)
					client->tapped(a_point);
			}
			if (!end)
				return { RunStatus::Ran };
			a_state.endedFrame[a_declared] = frame.frame;
			return SubmitSegment(a_state, a_declared);
		}

		/** @brief The first step of a declared segment that takes a tap of a_anchor now, or kMaxSteps. */
		std::uint32_t TapStepAt(const State& a_state, std::uint32_t a_declared, Anchor a_anchor)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (declaredInfo[a_declared].steps[k].anchor == a_anchor && StepTakesTaps(a_state, a_declared, k))
					return k;
			return kMaxSteps;
		}

		std::pair<std::uint32_t, std::uint32_t> OpenStepAt(const State& a_state, Anchor a_anchor)
		{
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (WindowOpen(a_state, d))
					if (const auto k = TapStepAt(a_state, d, a_anchor); k < kMaxSteps)
						return { d, k };
			return { kDeclared, kMaxSteps };
		}

		/**
		 * @brief Asks for one stage's first recording for every slot, and does not wait. The first Begin whose slot finds its
		 * recording done installs it as the slot's schedule (Schedule keeps the requested entries). Until then the stage is absent.
		 */
		void PrimeStage(State& state, Segment a_segment, std::string_view a_caller)
		{
			auto lock = Guard();
			if (!RenderGraphRuntime::Get().IsActive())
				return;
			std::uint32_t ui = kDeclared;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (state.declaredEpochs[d] && declaredInfo[d].segment == a_segment)
					ui = d;
			if (ui == kDeclared || state.host->StagedGeneration(EpochOfDeclared(ui)) != 0)
				return;
			const RenderGraph::Frame::SegmentFields wanted = DescribeDeclared(state, ui, true);
			if (wanted.graph)
				for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s)
					(void)RequestDeclared(state, ui, wanted, s, 0, fmt::format(" (the first frame's, at {})", a_caller));
			if (wanted.graph)
				logger::info("[ORG] frame segments: the {}'s first schedule is asked for at {} for every frame slot (build {}); each slot switches it in when it is recorded",
					declaredInfo[ui].names.label, a_caller, wanted.graph);
		}
	}

	namespace detail
	{
		/** @brief A declared segment's fields for a frame against a build. a_keyed cuts it to what the key has present. */
		SegmentFields DescribeDeclaredFrom(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, const std::shared_ptr<const Snapshot>& a_built,
			const std::shared_ptr<std::vector<std::weak_ptr<org::RenderPass>>>& a_passes, std::uint64_t a_graph, const BuildKey* a_key, bool a_keyed)
		{
			SegmentFields fields;
			fields.declared = a_declaredByKind;
			if (!a_declaredByKind || !a_state.host)
				return fields;
			const auto& built = a_built;
			if (!built)
				return fields;  // graph 0: not built yet
			fields.graph = a_graph;
			const auto& clients = SegmentClients(*built, a_declared);
			// A stage with no client has nothing to record, so it is absent from the frame.
			if (clients.empty()) {
				fields.graph = 0;
				return fields;
			}
			fields.clients = static_cast<std::uint32_t>(clients.size());
			for (const auto& client : clients)
				if (client->rows) {
					std::array<std::uint64_t, 4> rows{};
					a_state.describingAgainst = a_key;
					a_state.describingClient = client.get();
					client->rows(rows);
					a_state.describingAgainst = nullptr;
					a_state.describingClient = nullptr;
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
			// What the build's key left out is off in the description.
			if (a_keyed)
				CutToKey(fields, a_key, clients);
			// A kept recording binds the revisions its passes depend on beyond their bindings, so they go in the description.
			// A pass that cannot tell is logged once per build.
			if (const auto& passes = a_passes) {
				Util::Fnv1a hash;
				std::uint32_t untold = 0;
				for (const auto& weak : *passes) {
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
			}
			return fields;
		}

		/**
		* @brief The segment recording for a_fields, kept or newly requested from the host's thread. Never waits. Render owner.
		* A kept one that failed stops the game (EpochRecordings::Cache). Requests outside BeginFrame count as mid-frame re-records.
		* a_versions names the versions it binds, which may be pending. A recording for other versions is another entry.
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
			// A recording of the versions current when it was made, which a frame revision replaced since, never runs again.
			const auto replaced = [&](const SegmentRecordings::Cache::Status& a_status) {
				// One that bound a backing that moved since (a relocation) is recorded again too. The schedule keeps it until the
				// new recording is ready.
				return (a_versions.serial == 0 && !a_state.host->EpochRecordingVersionsCurrent(*a_status.recordings.front(), a_slot)) ||
				       !a_state.host->EpochRecordingBackingsCurrent(*a_status.recordings.front(), a_slot);
			};
			const auto describe = [&] {
				return fmt::format("the {} (graph build {}, clients on {:#x} of {}, pass revisions {:#x}, frame slot {})",
					declaredInfo[a_declared].names.label, a_fields.graph, a_fields.clientsOn, a_fields.clients, a_fields.passes, a_slot);
			};
			if (auto kept = recordings.cache.Find(key, a_frame, replaced, describe))
				return kept;
			std::string reason = recordings.any ? RenderGraph::Frame::DiffFields(recordings.last, a_fields) : std::string("the first description");
			if (reason.empty()) {
				// The description recorded for another slot or other versions already, or a recording of it that a build dropped.
				const bool other = recordings.cache.AnyOf([&](const SegmentRecording& a_entry) { return a_entry.hash == hash && a_entry.key.slot != a_slot; });
				const bool otherVersions = recordings.cache.AnyOf([&](const SegmentRecording& a_entry) {
					return a_entry.hash == hash && a_entry.key.slot == a_slot && a_entry.key.versionsSerial != a_versions.serial;
				});
				reason = other ? fmt::format("the same description, for slot {}", a_slot) :
				         otherVersions ? fmt::format("the same description, for named versions {}", a_versions.serial) :
				                         std::string("the same description, a build dropped its last recording");
			}
			recordings.last = a_fields;
			recordings.any = true;
			// The cache drops recordings of an older build, which keep its graph and alias pools alive, tens of MB each.
			// The staged build's stay. It needs every slot ready to switch in, and alternating descriptions would starve it.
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
			// A failed recording stops the game inside the service. A drop is kept so the next request asks again.
			// A refused post (async epochs off) settles the entry with an error, which stops the game when it is asked for again.
			(void)recordings.cache.Post(*a_state.host, entry, epoch, { std::move(data) }, a_fields.graph, a_slot,
				fmt::format("the {} (slot {})", declaredInfo[a_declared].names.label, a_slot));
			return entry;
		}

		/** @brief Drops what a stage's taps staged this frame without committing it. Render owner. */
		void DropStaged(State& a_state, std::uint32_t a_declared)
		{
			a_state.stagedFrame[a_declared] = 0;
			CloseStagingWindow(a_state, a_declared);
			a_state.stagedExecuted[a_declared].clear();
			a_state.stagedDone[a_declared].clear();
			a_state.stagedOwners[a_declared].reset();
			UpdateStagesOpen(a_state);
		}

		/** @brief Whether a declared segment's window is open now. Render owner. */
		bool WindowOpen(const State& a_state, std::uint32_t a_declared)
		{
			const auto& frame = Driver::Current();
			const auto& fields = frame.Segment(static_cast<SegmentId>(a_declared));
			if (!a_state.declaredEpochs[a_declared] || !fields.declared || !fields.graph || a_state.endedFrame[a_declared] == frame.frame)
				return false;
			if (a_state.stagedFrame[a_declared] == frame.frame)
				return true;
			// An earlier point-ended stage that staged nothing does not hold this one back, since this stage's first tap ends it.
			// A stage that opens last, the UI stage, waits for every earlier stage to end.
			const bool last = declaredInfo[a_declared].opensLast;
			for (std::uint32_t before = 0; before < a_declared; ++before)
				if (a_state.declaredEpochs[before] && frame.Segment(static_cast<SegmentId>(before)).declared && a_state.endedFrame[before] != frame.frame &&
					(last || !(PointEnded(before) && a_state.stagedFrame[before] != frame.frame)))
					return false;
			return true;
		}

		/** @brief Whether a step takes its anchor's taps now. An untilLater step does so until a later step of its stage taps, a nextWhenFull step until it is full. */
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

		/** @brief Whether this frame's kind draws the world: its recipe has more than the UI stage. */
		bool WorldKindNow()
		{
			const auto& frame = Driver::Current();
			return Table::KindOf(frame.kind, frame.capture).count > 1;
		}

		bool WorldStepsEnded(const State& a_state, std::uint32_t a_declared)
		{
			return WorldKindNow() && a_state.worldEndedFrame[a_declared] == Driver::Current().frame;
		}

		/** @brief The stage's world steps while they take no taps: in a frame kind without the world, or after EndWorldSteps this frame. */
		StepMask ClosedSteps(const State& a_state, std::uint32_t a_declared)
		{
			const std::uint32_t world = declaredInfo[a_declared].worldSteps;
			if (!world || (WorldKindNow() && a_state.worldEndedFrame[a_declared] != Driver::Current().frame))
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
		// A point-ended stage commits just before the next GPU work in its table entry's commitBefore list.
		// These are frames where its usual commit point, the blended draw or the present, did not come first.
		// A stage that commits before the epoch only while it holds work stays open when it staged nothing this frame.
		if (a_segment != UINT32_MAX && state.host && IsRenderOwner())
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				const auto segment = static_cast<Segment>(a_segment);
				const bool always = std::ranges::find(declaredInfo[d].commitBefore, segment) != declaredInfo[d].commitBefore.end();
				const bool ifStaged = std::ranges::find(declaredInfo[d].commitBeforeIfStaged, segment) != declaredInfo[d].commitBeforeIfStaged.end();
				if (always || (ifStaged && state.stagedFrame[d] == RenderGraph::Frame::Driver::Current().frame))
					(void)TapPoint(static_cast<RenderGraph::Frame::SegmentId>(d));
			}
		// While a stage holds its ticket, other GPU work submitted now runs ahead of the stage's work. Counted by reason for the census.
		if (state.stagesOpen.load(std::memory_order_acquire) && IsRenderOwner()) {
			auto lock = Guard();
			bool own = false;
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				own = own || (state.stagedFrame[d] && a_segment == static_cast<std::uint32_t>(declaredInfo[d].segment));
			// Run already counted this epoch, and its submission is the same GPU work.
			const bool counted = a_segment != UINT32_MAX && state.insideHeldCounted == a_segment;
			if (counted)
				state.insideHeldCounted = UINT32_MAX;
			if (!own && !counted && !state.submittingStage.load(std::memory_order_relaxed)) {
				const char* why = a_segment != UINT32_MAX ? Interned(fmt::format("{} (epoch {})", a_why, a_segment)) : a_why;
				auto found = std::ranges::find_if(state.insideHeld, [&](const auto& a_entry) { return std::string_view(a_entry.first) == why; });
				if (found == state.insideHeld.end())
					state.insideHeld.emplace_back(why, 1);
				else
					++found->second;
				if (++state.insideHeldLines <= 32) {
					std::string held;
					for (std::uint32_t d = 0; d < kDeclared; ++d)
						if (state.stagedFrame[d])
							held += fmt::format("{}{}", held.empty() ? "" : ", ", declaredInfo[d].names.label);
					logger::warn("[ORG] frame segments: {} was submitted between the first tap and the commit of the {}; it runs ahead of the stage's work (frame {})", why, held,
						RenderGraph::FrameClock::BeginFrame());
				}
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

	bool HeldByStage(Anchor a_anchor)
	{
		const auto& state = Anchors();
		const std::uint32_t index = IndexOf(a_anchor);
		return state.frozen && index < kAnchors && DeclaredOfAnchor(state, index) < kDeclared;
	}

	void DropKeptRecordings(Anchor a_anchor, std::string_view a_why)
	{
		auto lock = Guard();
		auto& state = Anchors();
		const std::uint32_t index = IndexOf(a_anchor);
		if (!state.frozen || index >= kAnchors)
			return;
		std::size_t dropped = 0;
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!state.declaredEpochs[d] || !(WholeAnchorsOf(d) >> index & 1u))
				continue;
			// A frame slot's schedule holds its own reference, so the recordings a frame runs on stay until it switches.
			auto& recordings = state.declaredRecordings[d];
			dropped += recordings.cache.EraseIf([&](const SegmentRecording& a_kept) { return a_kept.LockedStatus().settled; });
		}
		if (dropped)
			logger::info("[ORG] frame segments: dropped {} kept recordings of the stages that hold the {} anchor ({})", dropped, kInfo[index].name, a_why);
	}

	std::optional<std::uint32_t> FirstGraphInstance(Anchor a_anchor)
	{
		const std::uint32_t index = IndexOf(a_anchor);
		if (!Anchors().frozen || index >= kAnchors)
			return std::nullopt;
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (Anchors().declaredEpochs[d] && (WholeAnchorsOf(d) >> index & 1u))
				if (const auto k = StepAt(d, a_anchor); k < kMaxSteps)
					return declaredInfo[d].steps[k].firstInstance;
		return std::nullopt;
	}

	bool NamedByStage(std::string_view a_id)
	{
		const auto& state = Anchors();
		if (!state.frozen)
			return false;
		const auto& steps = NamedSteps(a_id);
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d] && steps[d])
				return true;
		return false;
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
			if (!state.declaredEpochs[d] || !ClientHolds(*client, d) || !WindowOpen(state, d))
				continue;
			if (const auto closed = ClosedSteps(state, d); closed && !(client->steps[d] & ~closed))
				continue;
			const auto& built = state.frameBuilt[d];
			if (!built || !built->HoldsDesc(client->desc))
				continue;
			// The client must be on in the frame's schedule: its passes do work only then.
			const auto& clients = SegmentClients(*built, d);
			const auto i = static_cast<std::size_t>(std::ranges::find(clients, client->desc) - clients.begin());
			if (i >= RenderGraph::Frame::kSegmentClients || !(frame.Segment(static_cast<SegmentId>(d)).clientsOn >> i & 1u))
				continue;
			// The stage opens here as at a first tap. The window was open, so the earlier stages staged nothing: ending them submits
			// nothing and runs no callback.
			if (state.stagedFrame[d] != frame.frame) {
				EndEarlierStages(state, d);
				state.host->HurryEpoch(EpochOfDeclared(d));
			}
			struct StagingScope
			{
				org::GraphHost& host;
				~StagingScope() { host.EndHeldRun(); }
			} scope{ *state.host };
			state.host->UseRun(state.stagingRun[d]);
			state.stagedFrame[d] = frame.frame;
			UpdateStagesOpen(state);
			a_write();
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
		// Each id's named steps, from the table's map.
		std::array<const std::array<StepMask, kDeclared>*, 8> namedSteps{};
		const std::size_t idCount = (std::min)(a_ids.size(), namedSteps.size());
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
			// The stage's last tapped step this frame (-1: none yet).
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
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!state.declaredEpochs[d] || d != static_cast<std::uint32_t>(a_segment))
				continue;
			for (std::uint32_t k = 0; k < declaredInfo[d].stepCount; ++k)
				if (declaredInfo[d].steps[k].point) {
					// An absent segment (no schedule this frame) ends here too, without drawing, so the later windows open.
					const auto& fields = Driver::Current().Segment(static_cast<SegmentId>(d));
					if (fields.declared && !fields.graph && state.endedFrame[d] != RenderGraph::FrameClock::BeginFrame())
						return TapDeclared(state, Point{}, d, k, {});
					return WindowOpen(state, d) ? TapDeclared(state, Point{}, d, k, {}) : RunResult{ RunStatus::Idle };
				}
		}
		return { RunStatus::Idle };
	}

	bool DescribingKey()
	{
		return Anchors().describingKey;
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
		const auto& state = Anchors();
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d])
				epochs.push_back(EpochOfDeclared(d));
		return epochs;
	}

	void BeginFrame(RenderGraph::Frame::Description& a_frame)
	{
		::EngineZones::BeginFrame(static_cast<std::uint8_t>(a_frame.kind));
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return;
		auto lock = Guard();
		if (!RenderGraphRuntime::Get().IsActive())
			return;
		using Kind = RenderGraph::Frame::Kind;
		// Drop values the last frame staged but never committed. The driver counts those.
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.stagedFrame[d] && state.stagedFrame[d] != a_frame.frame) {
				if (!Driver::LoadStartedThisFrame())
					logger::warn("[ORG] frame segments: the {} staged values that its commit never took by the frame's end; they are dropped",
						declaredInfo[d].names.label);
				DropStaged(state, d);
			}
		// Each segment takes its slot's schedule here and keeps it to the frame's end.
		// A world frame draws every stage. Other frame kinds draw the UI stage.
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			state.frameRecording[d].reset();
			state.frameBuilt[d].reset();
			state.frameWanted[d] = {};
			if (state.declaredEpochs[d]) {
				const bool inRecipe = RenderGraph::Frame::Recipes::KindHas(a_frame.kind, a_frame.capture, static_cast<SegmentId>(d));
				ZoneScopedN("CS.Anchors.Schedule");
				a_frame.segments[d] = Schedule(state, d, inRecipe, a_frame);
				// A present stage's frame inputs start empty for this frame.
				if (state.frameRecording[d])
					OpenInputs(state, d, a_frame.slot);
			}
		}
		// Each stage's key for its next build. The build is made off the render thread and switches in like any other.
		const bool kindSwitch = state.keyKind != Kind::Count && state.keyKind != a_frame.kind;
		state.keyKind = a_frame.kind;
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d]) {
				ZoneScopedN("CS.Anchors.UpdateKey");
				UpdateKey(state, d, RenderGraph::Frame::Recipes::KindHas(a_frame.kind, a_frame.capture, static_cast<SegmentId>(d)), a_frame, kindSwitch);
			}
	}

	RunResult Run(const Point& a_point)
	{
		ZoneScopedN("CS.FrameAnchors.Run");
		const RunDepthScope depth;
		auto& state = Anchors();
		const std::uint32_t index = IndexOf(a_point.anchor);
		if (index >= kAnchors || !state.host)
			return { RunStatus::Idle };
		// Ownership is checked under the mutex a claim takes: it cannot move in the middle of this run.
		auto lock = Guard();
		if (!IsRenderOwner())
			return { RunStatus::Refused };
		auto& runtime = RenderGraphRuntime::Get();
		if (!runtime.IsActive())
			return { RunStatus::Refused };
		ServiceRetiredTextures();
		// Failed epochs' clients were dropped at the adoption point (Frame::Driver::OnBegin), never in the middle of a frame.
		// The run happens when a client is active. Only active clients are listed: nothing below reads an inactive one.
		// A client registered after the build waits for the next build.
		std::vector<RunClient> clients;
		for (const auto i : state.anchorClients[index]) {
			const auto& client = state.clients[i];
			if (!client.desc->active || client.desc->active())
				clients.push_back({ client.desc, client.steps, client.frames });
		}
		bool work = !clients.empty();
		// Declared segments: an anchor a segment holds wholly is one of its taps whenever it fires.
		if (const auto declared = DeclaredOfAnchor(state, index); declared < kDeclared) {
			const auto step = TapStepAt(state, declared, a_point.anchor);
			if (step >= kMaxSteps) {
				Driver::NoteTapError(Driver::TapError::Repeated, static_cast<SegmentId>(declared), fmt::format("the {} tap fired after its steps took their last tap", kInfo[index].name));
				return { RunStatus::Idle };
			}
			return TapDeclared(state, a_point, declared, step, clients);
		}
		// At a shared anchor, clients a segment names commit into it while its window is open. The others are a mismatch.
		// A segment-only client draws nothing outside every open window.
		const auto dropSegmentOnly = [&](std::vector<RunClient>& a_clients, std::string_view a_why) {
			std::erase_if(a_clients, [&](const RunClient& a_client) {
				if (!a_client.desc->segmentOnly)
					return false;
				Driver::NoteTapError(Driver::TapError::NotDeclared, SegmentId::Count, fmt::format("{} had work at the {} tap {}", a_client.desc->id, kInfo[index].name, a_why));
				return true;
			});
		};
		if (work) {
			if (OpenStepAt(state, a_point.anchor).first < kDeclared) {
				std::vector<RunClient> others = clients;
				RunResult tapped{ RunStatus::Idle };
				// Two segments can be open at once. A stage whose commit point has not come yet, and the post stage after it.
				for (std::uint32_t declared = 0; declared < kDeclared; ++declared) {
					const auto first = StepAt(declared, a_point.anchor);
					if (first == kMaxSteps || !WindowOpen(state, declared))
						continue;
					const auto& built = state.frameBuilt[declared];
					// Each step at this anchor takes its own clients. The post stage has three ImageSpace steps.
					for (std::uint32_t k = first; k < declaredInfo[declared].stepCount; ++k) {
						const auto& stepInfo = declaredInfo[declared].steps[k];
						if (stepInfo.anchor != a_point.anchor || !StepTakesTaps(state, declared, k))
							continue;
						std::vector<RunClient> stepMembers;
						for (auto it = others.begin(); it != others.end();) {
							const bool member = built && (it->steps[declared] >> k & 1u) &&
							                    [&] {
								                    const auto* held = built->ClientOf(*it->desc);
								                    return held && SameClient(*held, it->desc);
							                    }();
							if (member) {
								stepMembers.push_back(*it);
								it = others.erase(it);
							} else {
								++it;
							}
						}
						// A client that commits once per segment run, active at a second run of its step: a mismatch. That run draws nothing.
						const bool again = state.stagedFrame[declared] == RenderGraph::FrameClock::BeginFrame() && state.stepTaps[declared][k] > 0 &&
						                   std::ranges::any_of(stepMembers, [](const RunClient& a_client) {
											   return !a_client.desc->repeats && a_client.desc->maxInstances <= 1;
										   });
						if (again) {
							Driver::NoteTapError(Driver::TapError::Repeated, static_cast<RenderGraph::Frame::SegmentId>(declared), fmt::format("the {} step ran again in one segment run", kInfo[index].name));
							break;
						}
						if (!stepMembers.empty()) {
							const auto result = TapDeclared(state, a_point, declared, k, stepMembers);
							if (tapped.status == RunStatus::Idle || !result)
								tapped = result;
						}
					}
				}
				dropSegmentOnly(others, "outside its segment's built graph");
				if (others.empty())
					return tapped;
				// The rest have no step that takes them now.
				clients = std::move(others);
			} else {
				dropSegmentOnly(clients, "outside its segment's window");
				work = !clients.empty();
			}
		}
		if (!work)
			return { RunStatus::Idle };
		// Anchors have no epochs of their own, so work here is a mismatch and draws nothing.
		std::string ids;
		for (const auto& client : clients)
			ids += (ids.empty() ? "" : ",") + client.desc->id;
		Driver::NoteTapError(Driver::TapError::OwnEpoch, SegmentId::Count,
			fmt::format("the {} anchor had work outside every stage's step (clients [{}]); no stage of the frame has a place for it", kInfo[index].name, ids));
		return { RunStatus::Idle };
	}

	void PrimeStages(std::string_view a_caller)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner())
			return;
		// The session's first frames are a Bink movie's, then the main menu's: the UI stage is ready before them.
		PrimeStage(state, RenderGraphRuntime::StageSegment(static_cast<std::uint32_t>(RenderGraph::Frame::SegmentId::Ui)), a_caller);
	}
}
