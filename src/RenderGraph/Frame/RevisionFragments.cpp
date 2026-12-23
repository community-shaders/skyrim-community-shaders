/**
* @brief The frame revision's fragment sources: their registration and segments, the fragments they post, which are held for the
* revision in preparation or adopted alone, and the checks of a fragment's builds against the revision's.
*/
#include "RenderGraph/Frame/RevisionInternal.h"
#include "Snapshot/Holders.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		/** @brief The source that owns a_segment, or kMaxFragmentSources. */
		FragmentSourceId SourceOfSegment(const Coordinator& a_coordinator, std::uint32_t a_segment)
		{
			return a_segment < kMaxSegments ? a_coordinator.segmentSource[a_segment] : kMaxFragmentSources;
		}

		/** @brief The source whose segment runs as a_epoch, or kMaxFragmentSources. */
		FragmentSourceId SourceOfEpoch(const Coordinator& a_coordinator, std::uint32_t a_epoch)
		{
			using Segment = RenderGraphRuntime::Segment;
			for (std::uint32_t s = 0; s < static_cast<std::uint32_t>(Segment::Count) && s < kMaxSegments; ++s)
				if (a_coordinator.segmentSource[s] != kMaxFragmentSources && RenderGraphRuntime::EpochOf(static_cast<Segment>(s)) == a_epoch)
					return a_coordinator.segmentSource[s];
			return kMaxFragmentSources;
		}
	}

	namespace detail
	{
		/** @brief An epoch that is not a CS stage, named by its segment and its source. */
		std::string EpochText(std::uint32_t a_epoch)
		{
			using Segment = RenderGraphRuntime::Segment;
			const auto& coordinator = GetCoordinator();
			for (std::uint32_t s = 0; s < static_cast<std::uint32_t>(Segment::Count); ++s)
				if (RenderGraphRuntime::EpochOf(static_cast<Segment>(s)) == a_epoch) {
					const auto source = SourceOfSegment(coordinator, s);
					return source != kMaxFragmentSources ? fmt::format("{} epoch {} (segment {})", coordinator.sources[source]->source.name, a_epoch, s) :
					                                       fmt::format("epoch {} (segment {})", a_epoch, s);
				}
			return fmt::format("epoch {}", a_epoch);
		}

		/** @brief Marks the sources with epochs in the revision's closure. Render thread. */
		void NoteSourceMembers(const Coordinator& a_coordinator, PreparedRevision& a_revision)
		{
			for (const auto epoch : a_revision.others)
				if (const auto source = SourceOfEpoch(a_coordinator, epoch); source != kMaxFragmentSources)
					a_revision.sourceMembers |= 1u << source;
		}

		/** @brief Whether a_revision's closure has a_source's epochs. */
		bool HasSourceMember(const PreparedRevision* a_revision, FragmentSourceId a_source)
		{
			return a_revision && ((a_revision->sourceMembers >> a_source) & 1u);
		}
	}

	namespace
	{
		/**
		* @brief The graph host. Fragments with builds, reshapes and staged builds exist only while the graph runs, so a missing host
		* is fatal. a_what names the caller.
		*/
		org::GraphHost& RequireHost(std::string_view a_what)
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				RenderGraph::Fatal("frame revision", fmt::format("{}: the graph host is gone", a_what));
			return *host;
		}
	}

	namespace detail
	{
		/** @brief The host's build manager, which exists with the host. Fatal without it. */
		RenderGraph::BuildManager& RequireBuilds(std::string_view a_what)
		{
			auto* manager = RenderGraphRuntime::Get().Builds();
			if (!manager)
				RenderGraph::Fatal("frame revision", fmt::format("{}: the build manager is gone", a_what));
			return *manager;
		}
	}

	namespace
	{
		/** @brief Hands a fragment that is not adopted back to its source, and counts it. Render thread. */
		void DropFragment(Coordinator& a_coordinator, SourceState& a_state, Fragment a_fragment, FragmentDrop a_why, std::string_view a_text,
			std::span<const std::uint32_t> a_epochs = {})
		{
			{
				const std::lock_guard lock(a_coordinator.statsMutex);
				++a_coordinator.window.fragmentsDropped[static_cast<std::size_t>(a_why)];
				++a_coordinator.session.fragmentsDropped[static_cast<std::size_t>(a_why)];
			}
			a_state.source.drop(a_fragment.value, a_why, a_text, a_epochs);
		}
	}

	namespace
	{
		/** @brief Hands a_fragment to its source's stale path when its stamp is no longer the source's. Returns whether it did. */
		bool HandStale(const FragmentSource& a_source, std::optional<Fragment>& a_fragment)
		{
			if (!a_fragment || !a_source.current || a_source.current(a_fragment->stamp))
				return false;
			auto stale = std::move(*a_fragment);
			a_fragment.reset();
			if (a_source.stale)
				a_source.stale(std::move(stale));
			return true;
		}
	}

	namespace detail
	{
		/**
		* @brief Takes a source's newest posted fragment. One recorded against the revision in preparation is held for its adoption,
		* and the one held before is dropped. Any other is returned, to be adopted alone or dropped. Render thread.
		*/
		std::optional<Fragment> TakePosted(Coordinator& a_coordinator, FragmentSourceId a_source, std::optional<Fragment> a_fragment)
		{
			auto& state = *a_coordinator.sources[a_source];
			auto fragment = std::move(a_fragment);
			if (!fragment || HandStale(state.source, fragment))
				return std::nullopt;
			if (state.source.taken)
				state.source.taken(fragment->value);
			const auto* preparing = a_coordinator.preparing.get();
			const bool member = HasSourceMember(preparing, a_source);
			if (fragment->frameVersions == kAnyFrameVersions || !member || fragment->frameVersions != preparing->serial) {
				// A fragment with recordings on other versions while a revision waits for this source is a miss.
				if (fragment->frameVersions != kAnyFrameVersions && member)
					state.watch.NoteMiss(fmt::format("fragment {} names the versions of revision {}, and revision {} waits", fragment->serial,
						fragment->frameVersions, preparing->serial));
				return fragment;
			}
			if (state.held)
				DropFragment(a_coordinator, state, std::move(*state.held), FragmentDrop::Superseded, "a newer fragment was recorded for the same revision");
			state.held = std::move(fragment);
			return std::nullopt;
		}
	}

	namespace
	{
		/**
		* @brief Whether every build a_fragment's recordings are of is attached or staged. a_staged gets the staged ones, which attach
		* with it. a_why says which is neither. An outdated staged build (GraphHost::StagedOutdated) counts as replaced: it goes to
		* a_outdated, and the build that replaces it is still to come.
		*/
		bool FragmentBuildsReady(const Fragment& a_fragment, std::vector<std::uint32_t>& a_staged, std::string& a_why,
			std::vector<std::uint32_t>* a_outdated = nullptr)
		{
			a_staged.clear();
			if (a_fragment.builds.empty())
				return true;
			auto* host = &RequireHost("a fragment's builds");
			for (const auto& [epoch, generation] : a_fragment.builds) {
				const std::uint64_t attached = host->BuildGeneration(epoch);
				if (generation == attached)
					continue;
				const std::uint64_t staged = host->StagedGeneration(epoch);
				if (generation != 0 && generation == staged) {
					if (host->StagedOutdated(epoch)) {
						a_why = fmt::format("{}'s staged build {} was made before the epoch's configuration changed", EpochText(epoch), staged);
						if (a_outdated)
							a_outdated->push_back(epoch);
						return false;
					}
					if (std::ranges::find(a_staged, epoch) == a_staged.end())
						a_staged.push_back(epoch);
					continue;
				}
				a_why = fmt::format("{} was recorded on build {}, and its attached build is {}, its staged one {}", EpochText(epoch), generation, attached, staged);
				return false;
			}
			return true;
		}
	}

	namespace detail
	{
		/** @brief The epochs whose attached or staged graph declares a slot a_revision gives a new slice count. Render thread. */
		std::vector<std::uint32_t> ReshapeClosure(const PreparedRevision& a_revision)
		{
			if (a_revision.reshapes.empty())
				return {};
			auto* host = &RequireHost("a revision's reshapes");
			std::vector<const org::IVersionedResource*> slots;
			for (const auto& [slot, slices] : a_revision.reshapes)
				slots.push_back(slot.get());
			return host->EpochsDeclaring(slots);
		}
	}

	namespace
	{
		/**
		* @brief Whether a_fragment would attach a staged build of an epoch that declares a slot a_revision reshapes, or that its frame
		* placement changes. Such a build may be for the new slice count or the new layout, so it attaches only with that revision.
		* Render thread.
		*/
		bool TouchesReshape(const PreparedRevision& a_revision, const Fragment& a_fragment)
		{
			if (a_revision.reshapes.empty() && !a_revision.layout)
				return false;
			std::vector<std::uint32_t> staged;
			std::string why;
			if (!FragmentBuildsReady(a_fragment, staged, why) || staged.empty())
				return false;
			const auto closure = a_revision.layout ? a_revision.reshapeEpochs : ReshapeClosure(a_revision);
			return std::ranges::any_of(staged, [&](std::uint32_t a_epoch) { return std::ranges::find(closure, a_epoch) != closure.end(); });
		}
	}

	namespace detail
	{
		/**
		* @brief Whether a_fragment's recordings are on the staged builds of a_revision's reshape epochs, where one is staged. Those
		* builds are lowered for the new slice counts, or place from the new layout. Render thread.
		*/
		bool FragmentOnReshapeBuilds(const PreparedRevision& a_revision, const Fragment& a_fragment)
		{
			if (a_fragment.builds.empty())
				return true;
			auto* host = &RequireHost("a fragment's reshape builds");
			for (const auto& [epoch, build] : a_fragment.builds) {
				if (std::ranges::find(a_revision.reshapeEpochs, epoch) == a_revision.reshapeEpochs.end())
					continue;
				const std::uint64_t staged = host->StagedGeneration(epoch);
				if (staged && build != staged)
					return false;
			}
			return true;
		}

		/**
		* @brief Attaches every staged build of a revision that adopts a frame placement, as one set: the layout's, its stages' and those
		* its held fragments were recorded on. The host switches to the layout in the same step. False when the set isn't whole or the
		* host refused it, with nothing attached. Render thread, inside the adoption point.
		*/
		bool AttachLayoutBuilds(Coordinator& a_coordinator, PreparedRevision& a_revision, std::string& a_why)
		{
			auto& host = RequireHost("a frame placement's staged builds");
			std::vector<std::uint32_t> epochs;
			const auto add = [&](std::span<const std::uint32_t> a_epochs) {
				for (const auto epoch : a_epochs)
					if (host.StagedGeneration(epoch) && std::ranges::find(epochs, epoch) == epochs.end())
						epochs.push_back(epoch);
			};
			add(a_revision.reshapeEpochs);
			if (a_revision.recordings)
				add(FrameAnchors::RevisionStagedEpochs(*a_revision.recordings));
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
				if (const auto& held = a_coordinator.sources[s]->held; held && HasSourceMember(&a_revision, s)) {
					std::vector<std::uint32_t> staged;
					if (!FragmentBuildsReady(*held, staged, a_why))
						return false;
					add(staged);
				}
			const Boundary::Caller caller("revision");
			a_why = RequireBuilds("a frame placement's staged builds").AttachStaged(epochs);
			a_revision.buildsAttached = a_why.empty();
			return a_revision.buildsAttached;
		}

		/**
		* @brief Attaches the staged builds a_fragment was recorded on. False when it cannot be adopted: it is dropped then. Render
		* thread, inside the adoption point.
		*/
		bool AttachFragmentBuilds(Coordinator& a_coordinator, SourceState& a_state, Fragment& a_fragment)
		{
			std::vector<std::uint32_t> staged;
			std::vector<std::uint32_t> outdated;
			std::string why;
			if (!FragmentBuildsReady(a_fragment, staged, why, &outdated)) {
				DropFragment(a_coordinator, a_state, std::move(a_fragment), FragmentDrop::BuildReplaced, why, outdated);
				return false;
			}
			if (staged.empty())
				return true;
			const Boundary::Caller caller("fragment source");
			// A refusal goes to the source, which stops the game. Nothing of the revision was adopted yet.
			if (const auto refused = RequireBuilds("a fragment's staged builds").AttachStaged(staged); !refused.empty()) {
				DropFragment(a_coordinator, a_state, std::move(a_fragment), FragmentDrop::Refused, refused, staged);
				return false;
			}
			return true;
		}

		/** @brief Puts a source's fragment in a_draft. */
		void SetFragment(org::async::RevisionAssembler::Draft& a_draft, FragmentSourceId a_source, const Fragment& a_fragment)
		{
			auto buffersValue = std::make_shared<RevisionSourceBuffers>();
			buffersValue->serial = a_fragment.buffersSerial;
			const auto buffers = org::async::RevisionFragment::MakeReady(std::move(buffersValue));
			a_draft.Set(FragmentBuffersSlot(a_source), buffers);
			auto value = std::make_shared<RevisionSourceFragment>();
			value->serial = a_fragment.serial;
			value->frameVersions = a_fragment.frameVersions;
			a_draft.Set(FragmentSlot(a_source), org::async::RevisionFragment::MakeReady(std::move(value), { { FragmentBuffersSlot(a_source), buffers } }));
		}

		/** @brief Installs a fragment the revision assembler selected. Render thread, inside the adoption point. */
		void InstallFragment(SourceState& a_state, const Fragment& a_fragment)
		{
			const Boundary::Caller caller("fragment source");
			a_state.source.adopt(a_fragment.value);
		}

		/**
		* @brief Adopts a fragment that names no revision in preparation: alone, as a revision of its source's slots only, when it
		* names the adopted frame versions. Otherwise it is dropped. Render thread, inside the adoption point.
		*/
		bool AdoptAlone(Coordinator& a_coordinator, FragmentSourceId a_source, std::optional<Fragment>& a_fragment)
		{
			if (!a_fragment)
				return false;
			auto& state = *a_coordinator.sources[a_source];
			auto fragment = std::move(*a_fragment);
			a_fragment.reset();
			if (fragment.frameVersions != kAnyFrameVersions && fragment.frameVersions != state.adoptedVersions) {
				const auto text = fmt::format("its recordings name the frame versions of revision {}, and the frame runs those of revision {}", fragment.frameVersions,
					state.adoptedVersions);
				DropFragment(a_coordinator, state, std::move(fragment), FragmentDrop::Stale, text);
				return false;
			}
			if (const auto* preparing = a_coordinator.preparing.get(); preparing && TouchesReshape(*preparing, fragment)) {
				DropFragment(a_coordinator, state, std::move(fragment), FragmentDrop::Superseded,
					"its staged builds are for a new slice count, which attach with their frame revision");
				return false;
			}
			if (!AttachFragmentBuilds(a_coordinator, state, fragment))
				return false;
			auto& assembler = *a_coordinator.assembler;
			auto draft = assembler.Begin();
			SetFragment(draft, a_source, fragment);
			assembler.Seal(std::move(draft));
			if (!assembler.Collect().failures.empty() || assembler.TrySelect() != org::async::RevisionAssembler::Selection::Selected)
				RenderGraph::Fatal("frame revision", fmt::format("{} fragment {} was complete but not selected", state.source.name, fragment.serial));
			InstallFragment(state, fragment);
			const std::lock_guard lock(a_coordinator.statsMutex);
			++a_coordinator.window.fragmentsAlone;
			++a_coordinator.session.fragmentsAlone;
			return true;
		}

		/** @brief Whether every build a_fragment's recordings are of pins pipeline generation a_generation or a newer one. */
		bool FragmentPinned(const Fragment& a_fragment, std::uint64_t a_generation)
		{
			if (a_fragment.builds.empty())
				return true;
			auto* host = &RequireHost("a fragment's pipeline pins");
			for (const auto& [epoch, build] : a_fragment.builds) {
				// An epoch with no graph binds no pipeline, as EveryEpochAt skips it.
				if (!host->Graph(epoch))
					continue;
				if (PipelineVersions::BuildPin(*host, epoch, build) < a_generation)
					return false;
			}
			return true;
		}

		/** @brief Drops every fragment held for the revision in preparation. Render thread. */
		void DropHeldFragments(Coordinator& a_coordinator, std::string_view a_why)
		{
			for (std::uint32_t s = 0; s < a_coordinator.sourceCount; ++s)
				if (auto& state = *a_coordinator.sources[s]; state.held) {
					DropFragment(a_coordinator, state, std::move(*state.held), FragmentDrop::Superseded, a_why);
					state.held.reset();
				}
		}
	}

	FragmentSourceId RegisterFragmentSource(FragmentSource a_source)
	{
		auto& coordinator = GetCoordinator();
		if (coordinator.sourceCount >= kMaxFragmentSources)
			RenderGraph::Fatal("frame revision", fmt::format("more than {} fragment sources ({})", kMaxFragmentSources, a_source.name));
		if (!a_source.adopt || !a_source.drop)
			RenderGraph::Fatal("frame revision", fmt::format("the fragment source {} has no adopt or drop", a_source.name));
		const FragmentSourceId id = coordinator.sourceCount;
		for (const auto segment : a_source.segments) {
			if (segment >= kMaxSegments || coordinator.segmentSource[segment] != kMaxFragmentSources)
				RenderGraph::Fatal("frame revision", fmt::format("the fragment source {} names segment {}, which is out of range or another source's", a_source.name, segment));
			coordinator.segmentSource[segment] = static_cast<std::uint8_t>(id);
		}
		logger::info(
			"[ORG] frame revision: fragment source {} registered for segments [{}]; a revision with its epochs adopts its fragment recorded "
			"against it",
			a_source.name, fmt::format("{}", fmt::join(a_source.segments, ",")));
		coordinator.sources[id] = std::make_unique<SourceState>(std::move(a_source));
		++coordinator.sourceCount;
		return id;
	}

	std::vector<std::uint32_t> FragmentSegments()
	{
		const auto& coordinator = GetCoordinator();
		std::vector<std::uint32_t> segments;
		for (std::uint32_t s = 0; s < coordinator.sourceCount; ++s)
			segments.insert(segments.end(), coordinator.sources[s]->source.segments.begin(), coordinator.sources[s]->source.segments.end());
		return segments;
	}

	const char* FragmentSegmentLabel(std::uint32_t a_segment, bool a_inputs)
	{
		const auto& coordinator = GetCoordinator();
		const auto source = SourceOfSegment(coordinator, a_segment);
		if (source == kMaxFragmentSources)
			return nullptr;
		const auto& state = *coordinator.sources[source];
		const auto& segments = state.source.segments;
		const auto& labels = state.source.labels;
		for (std::size_t i = 0; i < segments.size() && i < labels.size(); ++i)
			if (segments[i] == a_segment) {
				const auto& label = a_inputs ? labels[i].second : labels[i].first;
				return label.empty() ? nullptr : label.c_str();
			}
		return nullptr;
	}

	void FragmentFrameStart(std::uint64_t a_frame)
	{
		auto& coordinator = GetCoordinator();
		for (std::uint32_t s = 0; s < coordinator.sourceCount; ++s)
			if (const auto& start = coordinator.sources[s]->source.frameStart)
				start(a_frame);
	}

	bool FragmentsDrawWorld()
	{
		auto& coordinator = GetCoordinator();
		for (std::uint32_t s = 0; s < coordinator.sourceCount; ++s)
			if (const auto& draws = coordinator.sources[s]->source.drawsWorld; draws && draws())
				return true;
		return false;
	}

	FragmentVersions FrameVersionsFor(FragmentSourceId a_source)
	{
		const auto& coordinator = GetCoordinator();
		if (a_source >= coordinator.sourceCount)
			return {};
		// The revision's pending versions, once its lane made them and the source is a member. A member revision that changes no
		// version (a shader reload) names the adopted ones, under its serial.
		if (const auto& preparing = coordinator.preparing; HasSourceMember(preparing.get(), a_source))
			return { preparing->serial, preparing->versionSet, preparing->variables };
		return { coordinator.sources[a_source]->adoptedVersions, nullptr, Vars::Lane::Adopted() };
	}

	void PublishFragment(FragmentSourceId a_source, Fragment a_fragment)
	{
		auto& coordinator = GetCoordinator();
		if (a_source >= coordinator.sourceCount)
			RenderGraph::Fatal("frame revision", fmt::format("a fragment was published for source {}, which is not registered", a_source));
		// A replaced fragment is released here, on the poster's thread.
		auto& state = *coordinator.sources[a_source];
		auto posted = std::make_unique<Fragment>(std::move(a_fragment));
		auto* const mine = posted.get();
		const std::uint64_t stamp = mine->stamp;
		state.posted.Post(std::move(posted));
		// Published, then checked: a source's end that came first is seen here, and one that comes after takes it. Only this poster's own
		// fragment is taken back; a source has one poster.
		if (state.source.current && !state.source.current(stamp)) {
			Fragment* expected = mine;
			if (state.posted.slot.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
				std::unique_ptr<Fragment> back(mine);
				if (state.source.stale)
					state.source.stale(std::move(*back));
			}
		}
	}

	std::optional<Fragment> TakePostedFragment(FragmentSourceId a_source)
	{
		auto& coordinator = GetCoordinator();
		if (a_source >= coordinator.sourceCount)
			RenderGraph::Fatal("frame revision", fmt::format("a fragment was taken for source {}, which is not registered", a_source));
		auto& state = *coordinator.sources[a_source];
		auto posted = state.posted.Take();
		std::optional<Fragment> taken = posted ? std::optional<Fragment>(std::move(*posted)) : std::nullopt;
		HandStale(state.source, taken);
		return taken;
	}

	bool FragmentPosted(FragmentSourceId a_source)
	{
		auto& coordinator = GetCoordinator();
		return a_source < coordinator.sourceCount && coordinator.sources[a_source]->posted.slot.load(std::memory_order_acquire) != nullptr;
	}

	bool ReturnPostedFragment(FragmentSourceId a_source, Fragment a_fragment)
	{
		auto& coordinator = GetCoordinator();
		if (a_source >= coordinator.sourceCount)
			RenderGraph::Fatal("frame revision", fmt::format("a fragment was returned for source {}, which is not registered", a_source));
		auto returned = std::make_unique<Fragment>(std::move(a_fragment));
		Fragment* empty = nullptr;
		if (!coordinator.sources[a_source]->posted.slot.compare_exchange_strong(empty, returned.get(), std::memory_order_acq_rel))
			return false;
		returned.release();
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_revisionRetiringHolders = ::Snapshot::Holders::Register({ .name = "Revision.Retiring", .bound = ::Snapshot::Holders::Bound::Frame,
			.side = ::Snapshot::Holders::Side::Render,
			.count = [] {
				const auto& retiring = GetCoordinator().retiring;
				return ::Snapshot::Holders::Count{ .items = retiring.size(), .oldest = retiring.empty() ? 0 : retiring.front().first };
			},
			.watch = true, .holds = "a replaced revision kept until the frames that ran it are done" });
		[[maybe_unused]] const bool g_revisionReplacedHolders = ::Snapshot::Holders::Register({ .name = "Revision.ReplacedVersions", .bound = ::Snapshot::Holders::Bound::Frame,
			.side = ::Snapshot::Holders::Side::Render,
			.count = [] {
				::Snapshot::Holders::Count count;
				for (const auto& version : GetCoordinator().replaced)
					if (!version.resource.expired()) {
						++count.items;
						count.bytes += version.bytes;
						count.oldest = count.oldest ? std::min(count.oldest, version.replaced) : version.replaced;
					}
				return count;
			},
			.holds = "a GPU version an adoption replaced that something still holds" });
	}
}
