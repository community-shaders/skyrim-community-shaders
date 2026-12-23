/**
* @brief The revision in preparation once its lane is done: its recordings and input waits, supersession, the waits for builds and
* fragments, and its adoption whole with the fragments recorded against it (Adopt).
*/
#include "RenderGraph/Frame/RevisionInternal.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		std::string ErrorText(const std::exception_ptr& a_error)
		{
			try {
				std::rethrow_exception(a_error);
			} catch (const std::exception& e) {
				return e.what();
			} catch (...) {
			}
			return "unknown";
		}

		/** @brief Whether every twin of the revision is still the one it was planned for. Render thread. */
		bool StillPlanned(const PreparedRevision& a_revision, std::string& a_why)
		{
			for (std::size_t i = 0; i < a_revision.twins.size(); ++i) {
				auto* twin = a_revision.twins[i];
				if (a_revision.alive[i].expired()) {
					a_why = fmt::format("{} was destroyed", a_revision.names[i]);
					return false;
				}
				if (twin->Versioned() != a_revision.versions[i].slot || twin->CurrentExtent() != a_revision.from[i]) {
					a_why = fmt::format("{} was made again since", a_revision.names[i]);
					return false;
				}
			}
			return true;
		}

		/** @brief Drops a revision that can never be adopted. Its inputs stand and are prepared again. Supersession is never an error. */
		void Supersede(Coordinator& a_coordinator, std::string_view a_why)
		{
			auto revision = std::move(a_coordinator.preparing);
			logger::info("[ORG] frame revision {}: superseded before adoption ({}); its inputs are prepared again", revision->serial, a_why);
			// A fragment recorded for it can run no other. Its source records the next one against the adopted versions.
			DropHeldFragments(a_coordinator, "its frame revision was superseded");
			// The graphs built for its layout place from it, so the epochs are built again for the one in use.
			if (revision->layout && revision->host)
				(void)revision->host->BuildForPlacement(nullptr, "a new frame placement was given up");
			NoteNewInput(a_coordinator);
			for (auto& need : revision->needs)
				a_coordinator.carriedNeeds.push_back(std::move(need));
			a_coordinator.plannedSerial = 0;
			// Its variable changes count again against the adopted values.
			a_coordinator.startedVariables = Vars::Lane::Adopted();
			// Its buffer contents go back, unless newer ones came meanwhile.
			if (revision->buffers) {
				const std::lock_guard lock(a_coordinator.bufferMutex);
				for (const auto& entry : revision->buffers->buffers)
					if (const auto buffer = entry.buffer.lock(); buffer && !a_coordinator.bufferRequests.contains(entry.key))
						a_coordinator.bufferRequests[entry.key] = { buffer, entry.elements, entry.bytes, entry.payload, entry.twinAlive, entry.twin };
			}
			// So do its published textures.
			{
				const std::lock_guard lock(a_coordinator.textureMutex);
				for (auto& input : revision->textureRequests)
					if (const auto texture = input.texture.lock(); texture && !a_coordinator.textureRequests.contains(texture->Key()))
						a_coordinator.textureRequests[texture->Key()] = std::move(input);
			}
			const std::lock_guard lock(a_coordinator.statsMutex);
			++a_coordinator.window.superseded;
			++a_coordinator.session.superseded;
		}

		/**
		* @brief Adopts a ready revision whole, with the fragments recorded against it (a_fragments, by source). Their staged builds
		* attached already. Render thread, inside the adoption point.
		*/
		void Adopt(Coordinator& a_coordinator, std::uint64_t a_frame, std::span<const std::optional<Fragment>> a_fragments)
		{
			auto revision = std::move(a_coordinator.preparing);
			NoteNewInput(a_coordinator);
			std::uint32_t fragmentCount = 0;
			for (const auto& fragment : a_fragments)
				fragmentCount += fragment ? 1 : 0;
			auto& assembler = *a_coordinator.assembler;
			const auto stagedEpochs = revision->recordings ? FrameAnchors::RevisionStagedEpochs(*revision->recordings) : std::vector<std::uint32_t>{};
			// Sealed once complete, so it is selected in this Begin.
			auto draft = assembler.Begin();
			auto inputsValue = std::make_shared<RevisionInputs>();
			inputsValue->variables = revision->variables;
			// The variables are valid only with the work their changes needed.
			std::vector<org::async::RevisionFragment::Requirement> inputRequirements;
			if (revision->inputWaitsFragment)
				inputRequirements.push_back({ kRevisionInputWaits, revision->inputWaitsFragment });
			draft.Set(kRevisionInputWaits, revision->inputWaitsFragment);
			const auto inputs = org::async::RevisionFragment::MakeReady(std::move(inputsValue), std::move(inputRequirements));
			draft.Set(kRevisionInputs, inputs);
			draft.Set(kRevisionTextures, revision->made ? revision->made->fragment : nullptr);
			draft.Set(kRevisionBuffers, revision->buffersFragment);
			std::shared_ptr<const org::async::RevisionFragment> builds;
			if (!stagedEpochs.empty()) {
				auto value = std::make_shared<RevisionBuilds>();
				value->epochs = stagedEpochs;
				builds = org::async::RevisionFragment::MakeReady(std::move(value));
			}
			draft.Set(kRevisionBuilds, builds);
			std::vector<org::async::RevisionFragment::Requirement> requirements{ { kRevisionInputs, inputs } };
			if (revision->made)
				requirements.push_back({ kRevisionTextures, revision->made->fragment });
			if (revision->buffersFragment)
				requirements.push_back({ kRevisionBuffers, revision->buffersFragment });
			if (builds)
				requirements.push_back({ kRevisionBuilds, builds });
			auto memberValue = std::make_shared<RevisionMemberRecordings>();
			memberValue->recordings = revision->recordings;
			draft.Set(kRevisionRecordings, org::async::RevisionFragment::MakeReady(std::move(memberValue), std::move(requirements)));
			// Without a fragment of its own the revision inherits a source's adopted one.
			for (std::uint32_t s = 0; s < a_fragments.size(); ++s)
				if (a_fragments[s])
					SetFragment(draft, s, *a_fragments[s]);
			assembler.Seal(std::move(draft));
			const auto collected = assembler.Collect();
			if (!collected.failures.empty())
				RenderGraph::Fatal("frame revision", fmt::format("revision {} failed to assemble", revision->serial));
			if (assembler.TrySelect() != org::async::RevisionAssembler::Selection::Selected)
				RenderGraph::Fatal("frame revision", fmt::format("revision {} was complete but not selected", revision->serial));
			const auto lease = assembler.AcquireActive();
			const auto adoptedInputs = lease->Get<RevisionInputs>(kRevisionInputs);
			const auto inputWaits = lease->Get<RevisionInputWaits>(kRevisionInputWaits);
			const auto named = lease->Get<org::services::NamedVersions>(kRevisionTextures);
			const auto buffers = lease->Get<RevisionBuffers>(kRevisionBuffers);
			const auto attaching = lease->Get<RevisionBuilds>(kRevisionBuilds);
			const auto recorded = lease->Get<RevisionMemberRecordings>(kRevisionRecordings);
			if (static_cast<bool>(named) != static_cast<bool>(revision->made) || static_cast<bool>(buffers) != static_cast<bool>(revision->buffers) ||
				static_cast<bool>(attaching) != !stagedEpochs.empty() || !recorded || !adoptedInputs || !adoptedInputs->variables ||
				static_cast<bool>(inputWaits) != static_cast<bool>(revision->inputWaitsFragment))
				RenderGraph::Fatal("frame revision", fmt::format("revision {} was selected without its inputs, versions, builds or recordings", revision->serial));
			{
				const Boundary::Caller caller("revision");
				// The frame reads the variables of the revision it runs, and takes what their changes made outside the frame.
				Vars::Lane::Adopt(adoptedInputs->variables);
				a_coordinator.markAdoptedVariables.store(adoptedInputs->variables->Serial(), std::memory_order_release);
				a_coordinator.markRevision.store(revision->serial, std::memory_order_release);
				if (inputWaits)
					for (const auto& adopt : inputWaits->adopt)
						adopt();
				if (named)
					named->AdoptAll();
				for (std::size_t i = 0; i < revision->twins.size(); ++i) {
					// The twin's graph resource is still the old version's until AdoptPrepared. A prepared version is always new.
					WatchReplaced(a_coordinator, revision->twins[i]->Graph(), revision->names[i], a_frame);
					revision->twins[i]->AdoptPrepared(revision->versions[i]);
				}
				// The features' D3D11 wrappers follow the versions the twins just took.
				GraphResources::RetargetWrappers();
				if (buffers) {
					{
						const std::lock_guard lock(a_coordinator.bufferMutex);
						for (const auto& entry : buffers->buffers)
							if (const auto buffer = entry.buffer.lock()) {
								if (const auto old = buffer->Current(); old && old != entry.version)
									WatchReplaced(a_coordinator, old->resource, entry.name, a_frame);
								buffer->Adopt(entry.version);
								a_coordinator.adoptedPayloads[entry.key] = { buffer, entry.payload };
							}
					}
					// A declared buffer's twin makes its D3D11 export of the version and reads its count from it.
					for (const auto& entry : buffers->buffers)
						if (entry.twin && !entry.twinAlive.expired() && !entry.buffer.expired())
							entry.twin->AdoptVersion(entry.version, entry.elements);
				}
				// Holders of D3D11 handles over declared textures point them at the versions adopted now.
				std::vector<std::function<void()>> listeners;
				{
					auto& adopted = VersionsAdopted();
					const std::lock_guard lock(adopted.mutex);
					listeners = adopted.listeners;
				}
				for (const auto& listener : listeners)
					listener();
			}
			// The staged builds attach as one. A refusal is fatal: no frame may run a half-adopted revision.
			if (attaching && !revision->buildsAttached) {
				const Boundary::Caller caller("revision");
				if (const auto refused = RequireBuilds("a revision's staged builds").AttachStaged(attaching->epochs); !refused.empty()) {
					std::string epochs;
					for (const auto epoch : attaching->epochs)
						epochs += fmt::format("{}{}", epochs.empty() ? "" : ", ", EpochText(epoch));
					RenderGraph::Fatal("frame revision", fmt::format("revision {}'s staged builds of [{}] were refused at its adoption: {}", revision->serial, epochs, refused));
				}
			}
			if (recorded->recordings)
				FrameAnchors::InstallRevisionSchedules(*recorded->recordings, a_frame);
			// The stages' recording caches let go of every recording that binds a replaced version. The retiring revision below
			// keeps the old versions until the GPU is past the frames that ran them.
			if (const auto dropped = FrameAnchors::DropStaleVersionRecordings())
				logger::info("[ORG] frame revision {}: dropped {} kept stage recordings of replaced versions", revision->serial, dropped);
			// The sources' epochs take their recordings of the same versions in the same frame.
			for (std::uint32_t s = 0; s < a_fragments.size(); ++s)
				if (a_fragments[s])
					InstallFragment(*a_coordinator.sources[s], *a_fragments[s]);
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
				if (HasSourceMember(revision.get(), s))
					a_coordinator.sources[s]->adoptedVersions = revision->serial;
			// A member source without a fragment was not drawing. It stops drawing now, at the adoption point, not in a frame.
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
				if (HasSourceMember(revision.get(), s) && !(s < a_fragments.size() && a_fragments[s]) && a_coordinator.sources[s]->source.left) {
					const Boundary::Caller caller("fragment source");
					a_coordinator.sources[s]->source.left(revision->serial);
				}
			// The last revision's versions and recordings go once the GPU is past every frame submitted with them.
			if (a_coordinator.adopted)
				a_coordinator.retiring.emplace_back(Retirement::SubmittedPoint(), std::move(a_coordinator.adopted));
			for (std::size_t i = 0; i < revision->twins.size(); ++i)
				if (const auto it = a_coordinator.extents.find(revision->twins[i]);
					it != a_coordinator.extents.end() && it->second.extent == revision->to[i] && it->second.renew == revision->renews[i])
					a_coordinator.extents.erase(it);
			const auto members = revision->recordings ? FrameAnchors::RevisionMembers(*revision->recordings) : std::vector<std::string>{};
			const std::uint64_t inputFrames = a_frame > revision->firstInput ? a_frame - revision->firstInput : 0;
			const std::uint32_t bufferCount = buffers ? static_cast<std::uint32_t>(buffers->buffers.size()) : 0;
			{
				const std::lock_guard lock(a_coordinator.statsMutex);
				for (auto* stats : { &a_coordinator.window, &a_coordinator.session }) {
					++stats->adopted;
					stats->builds += stagedEpochs.size();
					stats->buffers += bufferCount;
					stats->variableRevisions += revision->changedVariables.empty() ? 0 : 1;
					stats->maxMembers = (std::max)(stats->maxMembers, static_cast<std::uint32_t>(members.size()));
					stats->maxRecordings = (std::max)(stats->maxRecordings, revision->recordingCount);
					stats->maxBuilds = (std::max)(stats->maxBuilds, static_cast<std::uint32_t>(stagedEpochs.size()));
					stats->inputFrames.Note(inputFrames);
					stats->fragmentsWithRevision += fragmentCount;
				}
			}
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
				std::string stages;
				for (const auto& member : members)
					stages += fmt::format("{}{}", stages.empty() ? "" : ", ", member);
				std::string others;
				for (const auto epoch : revision->others)
					others += fmt::format("{}{}", others.empty() ? "" : ", ", EpochText(epoch));
				std::string waits;
				for (const auto& input : revision->inputWaits)
					waits += fmt::format("{}{}", waits.empty() ? "" : ", ", input.wait.what);
				logger::info(
					"[ORG] frame revision {}: adopted at frame {} with every member stage, {} frames after its first input (prepared in {:.2f} ms "
					"on the lane); twins [{}]; buffers [{}]; variables [{}]; inputs [{}]; staged builds {}; member stages [{}] with {} recordings; not "
					"members [{}]; fragments {}",
					revision->serial, a_frame, inputFrames, revision->milliseconds, twins, bufferNames, revision->changedVariables, waits, stagedEpochs.size(),
					stages.empty() ? "none" : stages, revision->recordingCount, others.empty() ? "none" : others,
					fragmentCount ? fmt::format("{} recorded with it", fragmentCount) :
									std::string(revision->sourceMembers ? "none (the sources' epochs did not run)" : "kept"));
			}
			a_coordinator.adopted = std::move(revision);
		}

		/** @brief The slots whose versions the revision changes, for the closure. */
		std::vector<const org::IVersionedResource*> ChangedSlots(const PreparedRevision& a_revision, std::vector<std::shared_ptr<org::VersionedBuffer>>& a_held)
		{
			std::vector<const org::IVersionedResource*> slots;
			for (const auto& version : a_revision.versions)
				slots.push_back(version.slot.get());
			for (const auto& texture : a_revision.published)
				slots.push_back(texture.get());
			if (a_revision.buffers)
				for (const auto& entry : a_revision.buffers->buffers)
					if (auto buffer = entry.buffer.lock()) {
						slots.push_back(buffer.get());
						a_held.push_back(std::move(buffer));
					}
			return slots;
		}

		/**
		* @brief For a revision that changes slice counts (ORG array-size versions): asks once, after its versions are made, for new
		* graphs of every epoch that declares those slots. They are lowered for the new counts (GraphHost::BuildEpochGraph). Then
		* whether no epoch would run a graph lowered for another count after the adoption (GraphHost::EpochsAwaitingSlices). True
		* without reshapes. Render thread.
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
			static Util::ReasonLog s_awaiting("[ORG] frame revision: a new slice count waits for graphs built for it");
			s_awaiting.Report(fmt::format("epochs [{}]", fmt::join(awaiting, ", ")), fmt::format("revision {}", a_revision.serial));
			return false;
		}

		/**
		* @brief For a revision that adopts a frame placement: whether every graph the layout changes is built for it. Until the
		* recordings on them start, the revision gives way to a new texture extent or a newer layout, and is gone then. Render thread.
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
			a_revision.blocked = fmt::format("graphs of epochs [{}] for frame placement {}", fmt::join(awaiting, ", "), a_revision.layout->Id());
			return false;
		}

		/**
		* @brief Whether no staged build the revision or its held fragments attach is outdated (GraphHost::StagedOutdated). An outdated
		* one is a replaced build whose replacement is still to come: the revision waits for it and records again on it. Render thread.
		*/
		bool StagedBuildsCurrent(const Coordinator& a_coordinator, PreparedRevision& a_revision)
		{
			std::vector<std::uint32_t> outdated;
			const auto note = [&](std::uint32_t a_epoch) {
				if (a_revision.host->StagedOutdated(a_epoch) && std::ranges::find(outdated, a_epoch) == outdated.end())
					outdated.push_back(a_epoch);
			};
			if (a_revision.recordings)
				for (const auto epoch : FrameAnchors::RevisionStagedEpochs(*a_revision.recordings))
					note(epoch);
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
				if (const auto& held = a_coordinator.sources[s]->held; held && HasSourceMember(&a_revision, s))
					for (const auto& [epoch, build] : held->builds)
						if (build == a_revision.host->StagedGeneration(epoch))
							note(epoch);
			if (outdated.empty())
				return true;
			a_revision.blocked = fmt::format("new graphs of epochs [{}], whose configuration changed after they were staged", fmt::join(outdated, ", "));
			static Util::ReasonLog s_outdated("[ORG] frame revision: staged graphs are outdated, and their replacements are awaited");
			s_outdated.Report(fmt::format("epochs [{}]", fmt::join(outdated, ", ")), fmt::format("revision {}", a_revision.serial));
			return false;
		}

		/** @brief The state of a fragment the revision waits for. Fatal when it failed. */
		bool FragmentReady(const PreparedRevision& a_revision, const org::async::RevisionFragment* a_fragment, std::string_view a_what)
		{
			if (!a_fragment)
				return true;
			if (a_fragment->GetState() == org::async::RevisionFragment::State::Failed)
				RenderGraph::Fatal("frame revision", fmt::format("revision {}'s {} failed: {}", a_revision.serial, a_what, ErrorText(a_fragment->Error())));
			return a_fragment->GetState() == org::async::RevisionFragment::State::Ready;
		}

		/** @brief Polls the revision's input waits and resolves their fragment once all are ready. Fatal when one failed. Render thread. */
		bool PollInputs(PreparedRevision& a_revision)
		{
			if (!a_revision.inputWaitsFragment)
				return true;
			bool ready = true;
			for (auto& input : a_revision.inputWaits) {
				if (input.ready)
					continue;
				std::string why;
				switch (input.wait.poll(why)) {
				case InputState::Ready:
					input.ready = true;
					break;
				case InputState::Failed:
					a_revision.inputWaitsFragment->Fail(std::make_exception_ptr(std::runtime_error(fmt::format("{} for {}: {}", input.wait.what, input.variable, why))));
					break;
				case InputState::Pending:
					ready = false;
					break;
				}
			}
			if (ready && a_revision.inputWaitsFragment->GetState() == org::async::RevisionFragment::State::Pending) {
				auto value = std::make_shared<RevisionInputWaits>();
				for (const auto& input : a_revision.inputWaits)
					if (input.wait.adopt)
						value->adopt.push_back(input.wait.adopt);
				a_revision.inputWaitsFragment->Resolve(std::move(value));
			}
			return FragmentReady(a_revision, a_revision.inputWaitsFragment.get(), "input waits");
		}
	}

	namespace detail
	{
		/** @brief The revision in preparation, once the lane is done: recordings, then adoption. Render thread. */
		void Advance(Coordinator& a_coordinator, std::uint64_t a_frame)
		{
			auto& revision = *a_coordinator.preparing;
			if (!revision.error.empty())
				RenderGraph::Fatal("frame revision", fmt::format("revision {} could not be prepared: {}", revision.serial, revision.error));
			std::string why;
			if (!StillPlanned(revision, why)) {
				Supersede(a_coordinator, why);
				return;
			}
			// Inputs outside the frame (a swap chain replacement) run meanwhile. Only adoption waits for them.
			const bool inputsReady = PollInputs(revision);
			if (!revision.host) {
				// A revision of variables alone has no recordings to make.
				if (inputsReady)
					Adopt(a_coordinator, a_frame, {});
				else
					revision.blocked = "input waits";
				return;
			}
			// The zero fills and uploads run on the uploader's queue. Recordings wait for nothing, but the revision is adopted only once they are done.
			const bool texturesReady = FragmentReady(revision, revision.made ? revision.made->fragment.get() : nullptr, "texture versions' fills");
			const bool buffersReady = FragmentReady(revision, revision.buffersFragment.get(), "buffer uploads");
			if (!texturesReady || !buffersReady) {
				revision.blocked = !texturesReady ? "texture versions' fills" : "buffer uploads";
				return;
			}
			// A new slice count records and adopts only on graphs built for it. Frames keep the adopted revision meanwhile.
			if (!ReshapeBuildsReady(revision)) {
				revision.blocked = "graphs for a new slice count";
				return;
			}
			// So does a new frame placement.
			if (!LayoutBuildsReady(a_coordinator, revision))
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
				// Fragment sources' epochs among the others record against versionSet from their next build (FrameVersionsFor).
				NoteSourceMembers(a_coordinator, revision);
				// A change that reaches every graph (a shader reload) makes every source a member: each records its next fragment for it.
				if (revision.pipelineGeneration)
					for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
						revision.sourceMembers |= 1u << s;
				if (!revision.needs.empty())
					FrameAnchors::RequireBuilds(*revision.recordings, revision.needs);
				const std::lock_guard lock(a_coordinator.statsMutex);
				++a_coordinator.window.prepared;
				++a_coordinator.session.prepared;
			} else if (const auto slots = ChangedSlots(revision, held); !slots.empty()) {
				// Builds may change which graphs declare the slots, so the closure is taken again until adoption.
				FrameAnchors::AddRevisionMembers(*revision.recordings, revision.host->EpochsDeclaring(slots), revision.others);
				NoteSourceMembers(a_coordinator, revision);
			}
			const auto progress = FrameAnchors::AdvanceRevisionRecordings(*revision.recordings, a_frame);
			// A staged build found first is a new input: drops before it are not starvation.
			if (progress.newBuilds)
				a_coordinator.revisionWatch.NoteInput();
			if (progress.askedAgain) {
				const std::lock_guard lock(a_coordinator.statsMutex);
				a_coordinator.window.askedAgain += progress.askedAgain;
				a_coordinator.session.askedAgain += progress.askedAgain;
			}
			// Recordings dropped and asked again with no new input since are the revision's misses.
			if (!progress.ready)
				for (std::uint32_t i = 0; i < progress.askedAgain; ++i)
					if (a_coordinator.revisionWatch.NoteMiss(fmt::format("revision {} (inputs from frame {}, {} staged builds) asked again for its recordings ({}); "
																		 "still missing [{}]",
																 revision.serial, revision.firstInput, progress.builds,
																 progress.dropReasons.empty() ? "none" : progress.dropReasons, progress.waiting),
							static_cast<SegmentId>(progress.missing)))
						break;
			if (!progress.ready || !inputsReady) {
				revision.blocked = !progress.ready ? fmt::format("recordings (missing [{}])", progress.waiting) : std::string("input waits");
				return;
			}
			// The graphs an attach replaces are released once their GPU work is done and their own tasks have drained, which can
			// take seconds while the workers wait for a busy CPU. A revision with staged builds waits while many are still held,
			// so attaches never pile them up. Frames keep the adopted revision meanwhile.
			constexpr std::size_t kMaxRetiredGraphs = 64;
			if (const auto retired = revision.host->RetiredGraphCount(); progress.builds && retired >= kMaxRetiredGraphs) {
				static Util::ReasonLog s_retired("[ORG] frame revision: a revision with staged builds waits for replaced graphs to be released");
				s_retired.Report("too many held", fmt::format("{} held", retired));
				revision.blocked = fmt::format("{} replaced graphs still held", retired);
				return;
			}
			// With a source's epochs in its closure, the revision takes the source's fragment recorded against its versions while the
			// source draws (its epochs ran last frame). Until it comes, frames keep the adopted revision and fragments. Its staged builds
			// attach first: a failure drops that fragment, and the revision waits for the next one. A source that does not draw posts
			// no fragment, so then the revision adopts without one and the source's next fragment is recorded on it.
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s) {
				const auto& state = *a_coordinator.sources[s];
				// A source that draws and keeps posting fragments that cannot serve this revision is a schedule bug: its watch counts it.
				if (HasSourceMember(&revision, s) && state.drawing && !state.held) {
					static Util::ReasonLog s_noFragment("[ORG] frame revision: a revision waits for a drawing source's fragment");
					s_noFragment.Report(fmt::format("source {}{}", s, revision.pipelineGeneration ? " (shader reload)" : ""));
					revision.blocked = fmt::format("a fragment of drawing source {}", s);
					return;
				}
				// After a new slice count the fragment must be on the graphs built for it. The source records one on them, as they are
				// staged, and it replaces this one.
				if (!revision.reshapeEpochs.empty() && HasSourceMember(&revision, s) && state.held && !FragmentOnReshapeBuilds(revision, *state.held)) {
					static Util::ReasonLog s_reshapeFragment("[ORG] new slice count: the revision waits for a fragment on the graphs built for it");
					s_reshapeFragment.Report(fmt::format("source {}", s));
					revision.blocked = fmt::format("a fragment of source {} on the graphs for a new slice count", s);
					return;
				}
				// After a shader reload the fragment must be on the rebuilt graphs. The source records one on them once they are
				// staged, and it replaces this one. Not a miss: the builds are a new input still to come.
				if (revision.pipelineGeneration && HasSourceMember(&revision, s) && state.held && !FragmentPinned(*state.held, revision.pipelineGeneration)) {
					static Util::ReasonLog s_unpinned("[ORG] shader reload: the revision waits for a fragment on the rebuilt graphs");
					s_unpinned.Report(fmt::format("source {}", s));
					revision.blocked = fmt::format("a fragment of source {} on the rebuilt graphs", s);
					return;
				}
			}
			if (!StagedBuildsCurrent(a_coordinator, revision))
				return;
			// A layout's graphs attach as one set, before anything else of the revision is adopted.
			if (std::string refused; revision.layout && !AttachLayoutBuilds(a_coordinator, revision, refused)) {
				Supersede(a_coordinator, fmt::format("its frame placement's graphs could not attach: {}", refused));
				return;
			}
			std::array<std::optional<Fragment>, kMaxFragmentSources> fragments;
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s) {
				auto& state = *a_coordinator.sources[s];
				if (!HasSourceMember(&revision, s) || !state.held)
					continue;
				fragments[s] = std::move(state.held);
				state.held.reset();
				if (!AttachFragmentBuilds(a_coordinator, state, *fragments[s])) {
					state.watch.NoteMiss(fmt::format("a fragment for revision {} was dropped for its builds", revision.serial));
					// The others wait with the revision again.
					for (std::uint32_t o = 0; o < a_coordinator.sourceCount; ++o)
						if (o != s && fragments[o])
							a_coordinator.sources[o]->held = std::move(fragments[o]);
					revision.blocked = fmt::format("source {}'s fragment was dropped for its builds", s);
					return;
				}
			}
			revision.recordingCount = progress.recordings;
			Adopt(a_coordinator, a_frame, std::span<const std::optional<Fragment>>(fragments.data(), a_coordinator.sourceCount));
		}

		/**
		* @brief Logs once when the revision in preparation has not been adopted long after it was planned: the step it stops at and
		* where each fragment source stands. Frames keep the adopted revision meanwhile, so nothing else shows the wait. Render thread.
		*/
		void ReportStuck(Coordinator& a_coordinator, std::uint64_t a_frame)
		{
			constexpr std::uint64_t kStuckFrames = 600;
			auto* revision = a_coordinator.preparing.get();
			if (!revision || revision->stuckLogged || a_frame < revision->planned + kStuckFrames)
				return;
			revision->stuckLogged = true;
			std::string sources;
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s) {
				const auto& state = *a_coordinator.sources[s];
				sources += fmt::format("{}{} ({}): member {}, drawing {}, held {}, adopted versions {}", s ? "; " : "", s, state.source.name,
					HasSourceMember(revision, s), state.drawing,
					state.held ? fmt::format("fragment {} on versions {}", state.held->serial, state.held->frameVersions) : std::string("none"),
					state.adoptedVersions);
			}
			const std::string blocked = !revision->done.load(std::memory_order_acquire) ? std::string("the lane") :
			                            revision->blocked.empty()                       ? std::string("nothing named") :
			                                                                              revision->blocked;
			logger::warn("[ORG] frame revision {} is not adopted {} frames after it was planned (frame {}; variables [{}]): waits for {}; sources: {}",
				revision->serial, a_frame - revision->planned, revision->planned, revision->changedVariables, blocked, sources.empty() ? "none" : sources);
		}
	}
}
