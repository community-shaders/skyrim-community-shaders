// The frame revision's fragment source: the fragments it offers, held for the revision in preparation or adopted alone.
#include "RenderGraph/Frame/RevisionInternal.h"
#include "Snapshot/Holders.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>

namespace RenderGraph::Frame::Revision
{
	namespace
	{
		bool IsSourceSegment(const Coordinator& a_coordinator, std::uint32_t a_segment)
		{
			return a_coordinator.source && std::ranges::contains(a_coordinator.source->source.segments, a_segment);
		}

		/** @brief Fragments with builds, reshapes and staged builds exist only while the graph runs. a_what names the caller. */
		org::GraphHost& RequireHost(std::string_view a_what)
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				RenderGraph::Fatal("frame revision", fmt::format("{}: the graph host is gone", a_what));
			return *host;
		}

		/** @brief Hands a fragment that is not adopted back to its source. */
		void DropFragment(Coordinator& a_coordinator, Fragment a_fragment, FragmentDrop a_why, std::string_view a_text,
			std::span<const std::uint32_t> a_epochs = {})
		{
			a_coordinator.source->source.drop(a_fragment.value, a_why, a_text, a_epochs);
		}

		/**
		* @brief Whether every build the fragment was recorded on is attached or staged. a_staged gets the staged ones, which attach with it. An
		* outdated staged build (GraphHost::StagedOutdated) goes to a_outdated, and its replacement is still to come.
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

		/** @brief Whether the fragment would attach a staged build made for a_revision's slice counts or layout, which attaches only with
		*  that revision. */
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
		/** @brief For an epoch that is not a CS stage. */
		std::string EpochText(std::uint32_t a_epoch)
		{
			using Segment = RenderGraphRuntime::Segment;
			const auto& coordinator = GetCoordinator();
			for (std::uint32_t s = 0; s < static_cast<std::uint32_t>(Segment::Count); ++s)
				if (RenderGraphRuntime::EpochOf(static_cast<Segment>(s)) == a_epoch)
					return IsSourceSegment(coordinator, s) ? fmt::format("{} epoch {} (segment {})", coordinator.source->source.name, a_epoch, s) :
					                                         fmt::format("epoch {} (segment {})", a_epoch, s);
			return fmt::format("epoch {}", a_epoch);
		}

		/** @brief A revision with one of the source's epochs in its closure has the source as a member. */
		void NoteSourceMember(const Coordinator& a_coordinator, PreparedRevision& a_revision)
		{
			if (!a_coordinator.source)
				return;
			for (const auto segment : a_coordinator.source->source.segments)
				if (std::ranges::contains(a_revision.others, RenderGraphRuntime::EpochOf(static_cast<RenderGraphRuntime::Segment>(segment))))
					a_revision.sourceMember = true;
		}

		RenderGraph::BuildManager& RequireBuilds(std::string_view a_what)
		{
			auto* manager = RenderGraphRuntime::Get().Builds();
			if (!manager)
				RenderGraph::Fatal("frame revision", fmt::format("{}: the build manager is gone", a_what));
			return *manager;
		}

		/** @brief Holds a fragment recorded against the revision in preparation for its adoption. Any other stays in a_fragment, to be adopted
		*  alone or dropped. */
		void HoldForRevision(Coordinator& a_coordinator, std::optional<Fragment>& a_fragment)
		{
			const auto* preparing = a_coordinator.preparing.get();
			if (!a_fragment || a_fragment->frameVersions == kAnyFrameVersions || !preparing || !preparing->sourceMember)
				return;
			auto& state = *a_coordinator.source;
			if (a_fragment->frameVersions != preparing->serial) {
				// It is on other versions while a revision waits for this source.
				state.watch.NoteMiss(fmt::format("fragment {} names the versions of revision {}, and revision {} waits", a_fragment->serial,
					a_fragment->frameVersions, preparing->serial));
				return;
			}
			if (state.held)
				DropFragment(a_coordinator, std::move(*state.held), FragmentDrop::Superseded, "a newer fragment was recorded for the same revision");
			state.held = std::exchange(a_fragment, std::nullopt);
		}

		/** @brief The epochs whose graphs declare a slot that gets a new slice count. */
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

		/** @brief Drops the held fragment when it has a recording on another build than its epoch's staged one, or attached one with none staged. */
		void DropHeldOnOldBuild(Coordinator& a_coordinator, const PreparedRevision& a_revision)
		{
			auto& state = *a_coordinator.source;
			if (!state.held)
				return;
			const auto& host = *a_revision.host;
			std::vector<std::uint32_t> replaced;
			std::string why;
			for (const auto& [epoch, build] : state.held->builds) {
				const std::uint64_t staged = host.StagedGeneration(epoch);
				const std::uint64_t newest = staged ? staged : host.BuildGeneration(epoch);
				if (build == newest)
					continue;
				why += fmt::format("{}{} was recorded on build {}, and its newest is {}", why.empty() ? "" : "; ", EpochText(epoch), build, newest);
				if (staged)
					replaced.push_back(epoch);
			}
			if (why.empty())
				return;
			// A staged build is a new input of the source. Without one, fragments that never fit are a schedule bug.
			if (replaced.empty())
				state.watch.NoteMiss(fmt::format("a fragment for revision {} was dropped for its builds", a_revision.serial));
			DropFragment(a_coordinator, std::move(*std::exchange(state.held, std::nullopt)), FragmentDrop::BuildReplaced, why, replaced);
		}

		/** @brief Attaches the staged builds a_fragment was recorded on, or drops it and returns false. Inside the adoption point. */
		bool AttachFragmentBuilds(Coordinator& a_coordinator, Fragment& a_fragment)
		{
			std::vector<std::uint32_t> staged;
			std::vector<std::uint32_t> outdated;
			std::string why;
			if (!FragmentBuildsReady(a_fragment, staged, why, &outdated)) {
				DropFragment(a_coordinator, std::move(a_fragment), FragmentDrop::BuildReplaced, why, outdated);
				return false;
			}
			if (staged.empty())
				return true;
			// The source stops the game then.
			if (const auto refused = RequireBuilds("a fragment's staged builds").AttachStaged(staged); !refused.empty()) {
				DropFragment(a_coordinator, std::move(a_fragment), FragmentDrop::Refused, refused, staged);
				return false;
			}
			return true;
		}

		/** @brief Its builds are attached. Inside the adoption point. */
		void InstallFragment(const Coordinator& a_coordinator, const Fragment& a_fragment)
		{
			a_coordinator.source->source.adopt(a_fragment.value);
		}

		/** @brief Adopts a fragment on the adopted frame versions without a revision, or drops it. Inside the adoption point. */
		void AdoptAlone(Coordinator& a_coordinator, std::optional<Fragment>& a_fragment)
		{
			if (!a_fragment)
				return;
			const auto& state = *a_coordinator.source;
			auto fragment = std::move(*a_fragment);
			a_fragment.reset();
			if (fragment.frameVersions != kAnyFrameVersions && fragment.frameVersions != state.adoptedVersions) {
				const auto text = fmt::format("its recordings name the frame versions of revision {}, and the frame runs those of revision {}", fragment.frameVersions,
					state.adoptedVersions);
				DropFragment(a_coordinator, std::move(fragment), FragmentDrop::Stale, text);
				return;
			}
			if (const auto* preparing = a_coordinator.preparing.get(); preparing && TouchesReshape(*preparing, fragment)) {
				DropFragment(a_coordinator, std::move(fragment), FragmentDrop::Superseded,
					"its staged builds are for a new slice count, which attach with their frame revision");
				return;
			}
			if (!AttachFragmentBuilds(a_coordinator, fragment))
				return;
			InstallFragment(a_coordinator, fragment);
		}

		void DropHeldFragment(Coordinator& a_coordinator, std::string_view a_why)
		{
			if (!a_coordinator.source || !a_coordinator.source->held)
				return;
			auto held = std::move(*a_coordinator.source->held);
			a_coordinator.source->held.reset();
			DropFragment(a_coordinator, std::move(held), FragmentDrop::Superseded, a_why);
		}
	}

	void RegisterFragmentSource(FragmentSource a_source)
	{
		auto& coordinator = GetCoordinator();
		if (coordinator.source)
			RenderGraph::Fatal("frame revision", fmt::format("a second fragment source ({})", a_source.name));
		if (!a_source.atBegin || !a_source.adopt || !a_source.drop)
			RenderGraph::Fatal("frame revision", fmt::format("the fragment source {} has no atBegin, adopt or drop", a_source.name));
		logger::info(
			"[ORG] frame revision: fragment source {} registered for segments [{}]; a revision with its epochs adopts its fragment recorded "
			"against it",
			a_source.name, fmt::format("{}", fmt::join(a_source.segments, ",")));
		coordinator.source = std::make_unique<SourceState>(std::move(a_source));
	}

	std::vector<std::uint32_t> FragmentSegments()
	{
		const auto& source = GetCoordinator().source;
		return source ? source->source.segments : std::vector<std::uint32_t>{};
	}

	const char* FragmentSegmentLabel(std::uint32_t a_segment, bool a_inputs)
	{
		const auto& coordinator = GetCoordinator();
		if (!coordinator.source)
			return nullptr;
		const auto& segments = coordinator.source->source.segments;
		const auto& labels = coordinator.source->source.labels;
		for (std::size_t i = 0; i < segments.size() && i < labels.size(); ++i)
			if (segments[i] == a_segment) {
				const auto& label = a_inputs ? labels[i].second : labels[i].first;
				return label.empty() ? nullptr : label.c_str();
			}
		return nullptr;
	}

	void FragmentFrameStart(std::uint64_t a_frame)
	{
		if (const auto& source = GetCoordinator().source; source && source->source.frameStart)
			source->source.frameStart(a_frame);
	}

	bool FragmentsDrawWorld()
	{
		const auto& source = GetCoordinator().source;
		return source && source->source.drawsWorld && source->source.drawsWorld();
	}

	FragmentVersions NextFragmentVersions()
	{
		const auto& coordinator = GetCoordinator();
		if (!coordinator.source)
			return {};
		// A member revision that changes no version, such as a shader reload, names the adopted ones under its serial.
		if (const auto& preparing = coordinator.preparing; preparing && preparing->sourceMember)
			return { preparing->serial, preparing->versionSet, preparing->variables };
		return { coordinator.source->adoptedVersions, nullptr, Vars::Lane::Adopted() };
	}

	namespace
	{
		[[maybe_unused]] const bool g_revisionReplacedHolders = ::Snapshot::Holders::Register({ .name = "Revision.ReplacedVersions", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Render, .count = [] {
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
