// The revision in preparation once its versions are made: its recordings, what it waits for, and its adoption.
#include "RenderGraph/Frame/RevisionInternal.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostAccess.h>

#include <iterator>

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		/** @brief Why a twin is no longer the one the revision was planned for, or empty. */
		std::string WhyOutdated(const PreparedRevision& a_revision)
		{
			for (std::size_t i = 0; i < a_revision.twins.size(); ++i) {
				if (a_revision.alive[i].expired())
					return fmt::format("{} was destroyed", a_revision.names[i]);
				auto* twin = a_revision.twins[i];
				if (twin->Versioned() != a_revision.versions[i].slot || twin->CurrentExtent() != a_revision.from[i])
					return fmt::format("{} was made again since", a_revision.names[i]);
			}
			return {};
		}

		/** @brief Drops a revision that can never be adopted. Its inputs are prepared again. */
		void Supersede(Coordinator& a_coordinator, std::string_view a_why)
		{
			auto revision = std::move(a_coordinator.preparing);
			logger::info("[ORG] frame revision {}: superseded before adoption ({}); its inputs are prepared again", revision->serial, a_why);
			DropHeldFragment(a_coordinator, "its frame revision was superseded");
			// The graphs built for its layout place from it, so they are built again for the one in use.
			if (revision->layout && revision->host)
				(void)revision->host->BuildForPlacement(nullptr, "a new frame placement was given up");
			NoteNewInput(a_coordinator);
			for (auto& need : revision->needs)
				a_coordinator.carriedNeeds.push_back(std::move(need));
			a_coordinator.plannedSerial = 0;
			// Its variable changes count again.
			a_coordinator.startedVariables = Vars::Lane::Adopted();
			// What it carried goes back, unless something newer came meanwhile.
			if (revision->buffers) {
				const std::lock_guard lock(a_coordinator.bufferMutex);
				for (const auto& entry : revision->buffers->buffers)
					if (const auto buffer = entry.buffer.lock(); buffer && !a_coordinator.bufferRequests.contains(entry.key))
						a_coordinator.bufferRequests[entry.key] = { buffer, entry.elements, entry.bytes, entry.version->owner, entry.twinAlive, entry.twin };
			}
			{
				const std::lock_guard lock(a_coordinator.textureMutex);
				for (auto& input : revision->textureRequests)
					if (const auto texture = input.texture.lock(); texture && !a_coordinator.textureRequests.contains(texture->Key()))
						a_coordinator.textureRequests[texture->Key()] = std::move(input);
			}
		}

		/**
		* @brief The driver workaround's step (OpenRenderGraph/DriverWorkarounds.h): writes the revision's new versions into the descriptor slots of
		* the versions they replace. It waits for an idle GPU, which can't deadlock: the submission thread holds only earlier frames, and those
		* wait for nothing the render thread has yet to do. Once nothing can refuse the revision, before any of it is adopted.
		*/
		void WriteKeptSlots(const PreparedRevision& a_revision)
		{
			ZoneScopedN("CS.Frame.Revision.WriteKeptSlots");
			std::vector<org::Resource*> made;
			for (const auto& version : a_revision.versions)
				made.push_back(version.image.get());
			if (a_revision.buffers)
				for (const auto& entry : a_revision.buffers->buffers)
					if (!entry.buffer.expired() && entry.version->buffer)
						made.push_back(entry.version->buffer.get());
			(void)org::host::TakeOverSlots(*a_revision.host, made);
		}

		/**
		* @brief Adopts a ready revision whole. Its staged builds and its fragment's attached already: a_attached. Inside the adoption point.
		*/
		void Adopt(Coordinator& a_coordinator, std::uint64_t a_frame, const std::optional<Fragment>& a_fragment, std::span<const std::uint32_t> a_attached = {})
		{
			auto revision = std::move(a_coordinator.preparing);
			NoteNewInput(a_coordinator);
			if (revision->keepsSlots && (!revision->versions.empty() || revision->buffers))
				WriteKeptSlots(*revision);
			if (revision->layout)
				a_coordinator.sizeMoves.PlacementAdopted(revision->layout->ContinuesBase());
			else if (revision->keepsSlots)
				a_coordinator.sizeMoves.SizeAdopted();
			const auto* named = revision->made ? revision->made->named.get() : nullptr;
			const auto& buffers = revision->buffers;
			Vars::Lane::Adopt(revision->variables);
			a_coordinator.markAdoptedVariables.store(revision->variables->Serial(), std::memory_order_release);
			a_coordinator.markRevision.store(revision->serial, std::memory_order_release);
			for (const auto& input : revision->inputWaits)
				if (input.wait.adopt)
					input.wait.adopt();
			if (named)
				named->AdoptAll();
			for (std::size_t i = 0; i < revision->twins.size(); ++i) {
				// Graph() is the old version's until AdoptPrepared.
				WatchReplaced(a_coordinator, revision->twins[i]->Graph(), revision->names[i], a_frame);
				revision->twins[i]->AdoptPrepared(revision->versions[i]);
			}
			if (buffers) {
				for (const auto& entry : buffers->buffers)
					if (const auto buffer = entry.buffer.lock()) {
						if (const auto old = buffer->Current(); old && old != entry.version)
							WatchReplaced(a_coordinator, old->resource, entry.name, a_frame);
						buffer->Adopt(entry.version);
					}
				for (const auto& entry : buffers->buffers)
					if (entry.twin && !entry.twinAlive.expired() && !entry.buffer.expired())
						entry.twin->AdoptVersion(entry.version, entry.elements);
			}
			// Holders of D3D11 handles over declared textures.
			std::vector<std::function<void()>> listeners;
			{
				auto& adopted = VersionsAdopted();
				const std::lock_guard lock(adopted.mutex);
				listeners = adopted.listeners;
			}
			for (const auto& listener : listeners)
				listener();
			if (revision->recordings)
				FrameAnchors::InstallRevisionSchedules(*revision->recordings, a_frame);
			// A frame in flight holds the recording it ran, and a recording its versions. ORG frees memory only behind the GPU.
			if (const auto dropped = FrameAnchors::DropStaleVersionRecordings())
				logger::info("[ORG] frame revision {}: dropped {} kept stage recordings of replaced versions", revision->serial, dropped);
			if (a_fragment)
				InstallFragment(a_coordinator, *a_fragment);
			if (revision->sourceMember) {
				auto& state = *a_coordinator.source;
				state.adoptedVersions = revision->serial;
				// A source without a fragment was not drawing. It is told here, at the adoption point.
				if (!a_fragment && state.source.left)
					state.source.left(revision->serial);
			}
			for (std::size_t i = 0; i < revision->twins.size(); ++i)
				if (const auto it = a_coordinator.extents.find(revision->twins[i]);
					it != a_coordinator.extents.end() && it->second.extent == revision->to[i] && it->second.renew == revision->renews[i])
					a_coordinator.extents.erase(it);
			const auto members = revision->recordings ? FrameAnchors::RevisionMembers(*revision->recordings) : std::vector<std::string>{};
			const std::uint64_t frames = a_frame - revision->started;
			if (++a_coordinator.adoptedLines <= 64 || a_coordinator.adoptedLines % 100 == 0) {
				std::string twins;
				for (std::size_t i = 0; i < revision->twins.size(); ++i)
					twins += fmt::format("{}{} {} -> {}", twins.empty() ? "" : ", ", revision->names[i], ExtentText(revision->from[i]), ExtentText(revision->to[i]));
				if (revision->layout)
					twins += fmt::format("{}frame placement {}", twins.empty() ? "" : ", ", revision->layout->Id());
				for (const auto& name : revision->publishedNames)
					twins += fmt::format("{}{} (published)", twins.empty() ? "" : ", ", name);
				std::string bufferNames;
				if (buffers)
					for (const auto& entry : buffers->buffers)
						bufferNames += fmt::format("{}{}", bufferNames.empty() ? "" : ", ", entry.name);
				std::string others;
				for (const auto epoch : revision->others)
					others += fmt::format("{}{}", others.empty() ? "" : ", ", EpochText(epoch));
				std::string waits;
				for (const auto& input : revision->inputWaits)
					waits += fmt::format("{}{}", waits.empty() ? "" : ", ", input.wait.what);
				logger::info(
					"[ORG] frame revision {}: adopted at frame {} with every member stage, {} frames after its start (prepared in {:.2f} ms "
					"off the render thread); twins [{}]; buffers [{}]; variables [{}]; inputs [{}]; staged builds {}; member stages [{}] with {} recordings; not "
					"members [{}]; fragment {}",
					revision->serial, a_frame, frames, revision->milliseconds, twins, bufferNames, revision->changedVariables, waits, a_attached.size(),
					members.empty() ? "none" : fmt::format("{}", fmt::join(members, ", ")), revision->recordingCount, others.empty() ? "none" : others,
					a_fragment ? "recorded with it" : revision->sourceMember ? "none (the source's epochs did not run)" :
																			   "kept");
			}
		}

		/** @brief Notes what the revision waits for, and logs each a_for once. Frames keep the adopted revision meanwhile. Returns false. */
		bool WaitFor(PreparedRevision& a_revision, std::string_view a_for, std::string_view a_detail = {})
		{
			a_revision.blocked = a_detail.empty() ? std::string(a_for) : fmt::format("{} ({})", a_for, a_detail);
			static Util::ReasonLog s_waits("[ORG] frame revision: an adoption waits for");
			s_waits.Report(a_for, a_detail.empty() ? fmt::format("revision {}", a_revision.serial) : fmt::format("revision {}: {}", a_revision.serial, a_detail));
			return false;
		}

		/**
		* @brief For new slice counts (ORG array-size versions): asks once for graphs lowered for them, then says whether no epoch would still run
		* a graph for another count.
		*/
		bool ReshapeBuildsReady(PreparedRevision& a_revision)
		{
			if (a_revision.reshapes.empty() || !a_revision.host)
				return true;
			if (!a_revision.reshapeBuildsAsked) {
				a_revision.reshapeBuildsAsked = true;
				a_revision.reshapeEpochs = ReshapeClosure(a_revision);
				std::vector<std::string> counts;
				for (const auto& [slot, slices] : a_revision.reshapes) {
					const auto current = slot->CurrentResource();
					counts.push_back(fmt::format("{} {} to {}", current ? current->GetName() : std::string("?"), current ? current->GetArraySize() : 0u, slices));
				}
				logger::info("[ORG] frame revision {}: new slice counts ({}); graphs of epochs [{}] are built for them and switch in with it", a_revision.serial,
					fmt::format("{}", fmt::join(counts, ", ")), fmt::format("{}", fmt::join(a_revision.reshapeEpochs, ", ")));
				if (!a_revision.reshapeEpochs.empty())
					RenderGraph::Builds::Ask({ .epochs = a_revision.reshapeEpochs }, fmt::format("frame revision {}: new slice counts", a_revision.serial));
			}
			std::vector<std::uint32_t> awaiting;
			for (const auto& [slot, slices] : a_revision.reshapes)
				for (const auto epoch : a_revision.host->EpochsAwaitingSlices(*slot, slices))
					if (std::ranges::find(awaiting, epoch) == awaiting.end())
						awaiting.push_back(epoch);
			if (awaiting.empty())
				return true;
			return WaitFor(a_revision, "graphs for a new slice count", fmt::format("epochs [{}]", fmt::join(awaiting, ", ")));
		}

		/**
		* @brief Whether every graph a new frame placement changes is built. Until its recordings start, the revision gives way to a new
		* texture extent or a newer layout, and is gone then.
		*/
		bool LayoutBuildsReady(Coordinator& a_coordinator, PreparedRevision& a_revision)
		{
			if (!a_revision.layout)
				return true;
			if (!a_revision.recordings) {
				const auto proposed = a_revision.host->ProposedFramePlacement();
				const bool newer = !proposed || proposed->PlacementHash() != a_revision.layout->PlacementHash();
				const bool extents = !a_coordinator.extents.empty() && a_coordinator.plannedSerial != a_coordinator.extentSerial;
				if (newer || extents) {
					Supersede(a_coordinator, extents ? "a texture has a new extent" : "the frame placement changed again");
					return false;
				}
			}
			const auto awaiting = a_revision.host->EpochsAwaitingPlacement();
			if (awaiting.empty())
				return true;
			return WaitFor(a_revision, "graphs for a new frame placement", fmt::format("epochs [{}] for placement {}", fmt::join(awaiting, ", "), a_revision.layout->Id()));
		}

		/**
		* @brief Whether the revision can switch to the newest graphs, those with a staged build to a_staged. A member's recordings must be on its
		* epoch's staged build where there is one, else on the attached one. The stages' are, so this drops a held fragment that is not, and waits
		* for the next one while its source draws.
		*/
		bool OnNewestBuilds(Coordinator& a_coordinator, PreparedRevision& a_revision, std::vector<std::uint32_t>& a_staged)
		{
			const auto& host = *a_revision.host;
			const auto add = [&](std::uint32_t a_epoch) {
				if (host.StagedGeneration(a_epoch) && !std::ranges::contains(a_staged, a_epoch))
					a_staged.push_back(a_epoch);
			};
			for (const auto epoch : FrameAnchors::RevisionStagedEpochs(*a_revision.recordings))
				add(epoch);
			if (a_revision.layout)
				for (const auto epoch : a_revision.reshapeEpochs)
					add(epoch);
			if (a_revision.sourceMember) {
				auto& state = *a_coordinator.source;
				// A load can run while the revision waits.
				if (state.held && state.source.takeBack)
					(void)state.source.takeBack(state.held);
				DropHeldOnOldBuild(a_coordinator, a_revision);
				if (state.held)
					for (const auto& build : state.held->builds)
						add(build.first);
				// While its source draws, the revision waits for a fragment recorded against its versions. A source that does not draw posts none:
				// the revision adopts without it, and its next fragment is recorded on the new versions. A source whose fragments never serve the
				// revision is a schedule bug, which its watch counts.
				else if (state.drawing)
					return WaitFor(a_revision, "a drawing source's fragment", state.source.name);
			}
			std::vector<std::uint32_t> outdated;
			std::ranges::copy_if(a_staged, std::back_inserter(outdated), [&](std::uint32_t a_epoch) { return host.StagedOutdated(a_epoch); });
			if (outdated.empty())
				return true;
			// Their replacements are still to come, and everything records again on those.
			return WaitFor(a_revision, "new graphs, as the staged ones are outdated", fmt::format("epochs [{}]", fmt::join(outdated, ", ")));
		}

		/** @brief Whether the uploads' copies are done. Null needs none. Fatal when one was cancelled. */
		bool UploadsDone(const PreparedRevision& a_revision, const org::async::GpuSubmissionSet* a_uploads, std::string_view a_what)
		{
			if (!a_uploads)
				return true;
			if (a_uploads->Failed())
				RenderGraph::Fatal("frame revision", fmt::format("revision {}'s {} failed: {}", a_revision.serial, a_what, a_uploads->Failure()));
			return a_uploads->Complete();
		}

		/** @brief Whether all are ready. Fatal when one failed. */
		bool PollInputs(PreparedRevision& a_revision)
		{
			bool ready = true;
			for (auto& input : a_revision.inputWaits) {
				if (input.ready)
					continue;
				std::string why;
				const auto state = input.wait.poll(why);
				if (state == InputState::Failed)
					RenderGraph::Fatal("frame revision",
						fmt::format("revision {}'s input waits failed: {} for {}: {}", a_revision.serial, input.wait.what, input.variable, why));
				input.ready = state == InputState::Ready;
				ready &= input.ready;
			}
			return ready;
		}
	}

	namespace detail
	{
		void Advance(Coordinator& a_coordinator, std::uint64_t a_frame)
		{
			auto& revision = *a_coordinator.preparing;
			if (!revision.error.empty())
				RenderGraph::Fatal("frame revision", fmt::format("revision {} could not be prepared: {}", revision.serial, revision.error));
			if (const auto why = WhyOutdated(revision); !why.empty()) {
				Supersede(a_coordinator, why);
				return;
			}
			// Inputs outside the frame, such as a swap chain replacement. Only the adoption waits for them.
			const bool inputsReady = PollInputs(revision);
			if (!revision.host) {
				// Only variables.
				if (inputsReady)
					Adopt(a_coordinator, a_frame, std::nullopt);
				else
					WaitFor(revision, "input waits");
				return;
			}
			const bool texturesReady = UploadsDone(revision, revision.made ? revision.made->ready.get() : nullptr, "texture versions' fills");
			const bool buffersReady = UploadsDone(revision, revision.bufferUploads.get(), "buffer uploads");
			if (!texturesReady || !buffersReady) {
				WaitFor(revision, !texturesReady ? "texture versions' fills" : "buffer uploads");
				return;
			}
			if (!ReshapeBuildsReady(revision) || !LayoutBuildsReady(a_coordinator, revision))
				return;
			std::vector<std::shared_ptr<org::VersionedBuffer>> held;
			if (!revision.recordings) {
				if (revision.layout)
					for (const auto epoch : revision.reshapeEpochs)
						if (std::ranges::find(revision.closure, epoch) == revision.closure.end())
							revision.closure.push_back(epoch);
				std::shared_ptr<const org::IResourceVersions> textures = revision.made ? revision.made->named : nullptr;
				if (textures || revision.buffers)
					revision.versionSet = std::make_shared<const org::services::ComposedVersions>(
						std::initializer_list<std::shared_ptr<const org::IResourceVersions>>{ textures, revision.buffers });
				revision.recordings = FrameAnchors::MakeRevisionRecordings(revision.closure, revision.versionSet, revision.versionSet ? revision.versionSet->Serial() : 0,
					revision.others);
				NoteSourceMember(a_coordinator, revision);
				// A shader reload reaches every graph, the source's too.
				if (revision.pipelineGeneration && a_coordinator.source)
					revision.sourceMember = true;
				if (!revision.needs.empty())
					FrameAnchors::RequireBuilds(*revision.recordings, revision.needs);
			} else if (const auto slots = ChangedSlots(revision, held); !slots.empty()) {
				// Builds may change which graphs declare the slots.
				FrameAnchors::AddRevisionMembers(*revision.recordings, revision.host->EpochsDeclaring(slots), revision.others);
				NoteSourceMember(a_coordinator, revision);
			}
			const auto progress = FrameAnchors::AdvanceRevisionRecordings(*revision.recordings, a_frame);
			// A new input: drops before it are not starvation.
			if (progress.newBuilds)
				a_coordinator.revisionWatch.NoteInput();
			if (!progress.ready)
				for (std::uint32_t i = 0; i < progress.askedAgain; ++i)
					if (a_coordinator.revisionWatch.NoteMiss(fmt::format("revision {} (started at frame {}, {} staged builds) asked again for its recordings ({}); "
																		 "still missing [{}]",
																 revision.serial, revision.started, progress.builds,
																 progress.dropReasons.empty() ? "none" : progress.dropReasons, progress.waiting),
							static_cast<SegmentId>(progress.missing)))
						break;
			if (!progress.ready || !inputsReady) {
				if (!progress.ready)
					WaitFor(revision, "recordings", fmt::format("missing [{}]", progress.waiting));
				else
					WaitFor(revision, "input waits");
				return;
			}
			// Replaced graphs go once the GPU and their own tasks are done, which can take seconds on a busy CPU. Waiting here keeps attaches
			// from piling them up.
			constexpr std::size_t kMaxRetiredGraphs = 64;
			if (const auto retired = revision.host->RetiredGraphCount(); progress.builds && retired >= kMaxRetiredGraphs) {
				WaitFor(revision, "the release of replaced graphs", fmt::format("{} held", retired));
				return;
			}
			std::vector<std::uint32_t> staged;
			if (!OnNewestBuilds(a_coordinator, revision, staged))
				return;
			// As one set and before anything is adopted, so a refusal leaves nothing half done. A graph built for a pending version binds that one
			// until it is current.
			if (!staged.empty()) {
				if (const auto refused = RequireBuilds("a revision's staged builds").AttachStaged(staged); !refused.empty()) {
					if (revision.layout) {
						Supersede(a_coordinator, fmt::format("its frame placement's graphs could not attach: {}", refused));
						return;
					}
					std::string epochs;
					for (const auto epoch : staged)
						epochs += fmt::format("{}{}", epochs.empty() ? "" : ", ", EpochText(epoch));
					RenderGraph::Fatal("frame revision", fmt::format("revision {}'s staged builds of [{}] were refused at its adoption: {}", revision.serial, epochs, refused));
				}
			}
			const auto fragment = revision.sourceMember ? std::exchange(a_coordinator.source->held, std::nullopt) : std::nullopt;
			revision.recordingCount = progress.recordings;
			Adopt(a_coordinator, a_frame, fragment, staged);
		}

		/** @brief Logs once where a revision is stuck. Frames keep the adopted one, so nothing else shows the wait. */
		void ReportStuck(Coordinator& a_coordinator, std::uint64_t a_frame)
		{
			constexpr std::uint64_t kStuckFrames = 600;
			auto* revision = a_coordinator.preparing.get();
			if (!revision || revision->stuckLogged || a_frame < revision->started + kStuckFrames)
				return;
			revision->stuckLogged = true;
			std::string source = "none";
			if (a_coordinator.source) {
				const auto& state = *a_coordinator.source;
				source = fmt::format("{}: member {}, drawing {}, held {}, adopted versions {}", state.source.name, revision->sourceMember, state.drawing,
					state.held ? fmt::format("fragment {} on versions {}", state.held->serial, state.held->frameVersions) : std::string("none"),
					state.adoptedVersions);
			}
			const std::string blocked = !revision->done.load(std::memory_order_acquire) ? std::string("its versions") :
			                            revision->blocked.empty()                       ? std::string("nothing named") :
			                                                                              revision->blocked;
			logger::warn("[ORG] frame revision {} is not adopted {} frames after its start (frame {}; variables [{}]): waits for {}; source {}",
				revision->serial, a_frame - revision->started, revision->started, revision->changedVariables, blocked, source);
		}
	}
}
