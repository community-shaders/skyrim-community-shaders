/**
* @brief The frame revision's coordinator and its entry points (Revision.h): install, the evaluation at setup, the adoption at each
* frame's Begin (AdoptLatest), the adoption mark and the census. The fragment sources are in RevisionFragments.cpp, the inputs and
* the lane in RevisionPrepare.cpp, adoption in RevisionAdopt.cpp, and the watch on replaced versions in RevisionMemory.cpp.
*/
#include "RenderGraph/Frame/RevisionInternal.h"
#if !defined(CS_RELEASE_PROFILE)
#	include "Testing/Testing.h"
#endif

namespace RenderGraph::Frame::Revision
{
	namespace detail
	{
		VersionsAdoptedListeners& VersionsAdopted()
		{
			static VersionsAdoptedListeners s_listeners;
			return s_listeners;
		}

		std::array<std::uint8_t, kMaxSegments> MakeSegmentSources()
		{
			std::array<std::uint8_t, kMaxSegments> sources{};
			sources.fill(static_cast<std::uint8_t>(kMaxFragmentSources));
			return sources;
		}

		Coordinator& GetCoordinator()
		{
			// Never destroyed: the lane may still finish a preparation during process teardown.
			static auto* coordinator = new Coordinator;
			return *coordinator;
		}

		std::string ExtentText(const Extent& a_extent)
		{
			return a_extent[2] > 1 ? fmt::format("{}x{}x{}", a_extent[0], a_extent[1], a_extent[2]) : fmt::format("{}x{}", a_extent[0], a_extent[1]);
		}
	}

	namespace
	{
		std::string Percentiles(const ValueCounts& a_values)
		{
			if (!a_values.total)
				return "none";
			const auto at = [&](double a_fraction) {
				auto rank = static_cast<std::uint64_t>(a_fraction * static_cast<double>(a_values.total - 1) + 0.5);
				for (std::size_t value = 0; value + 1 < a_values.counts.size(); ++value) {
					if (rank < a_values.counts[value])
						return static_cast<std::uint64_t>(value);
					rank -= a_values.counts[value];
				}
				return a_values.highest;
			};
			return fmt::format("{}/{}/{}", at(0.5), at(0.95), a_values.highest);
		}
	}

	void Install()
	{
		auto& coordinator = GetCoordinator();
		coordinator.installed = true;
		// Bound settings raise their variable from here on.
		CS::SettingRegistry::SetRaiseHook(&Vars::RaiseSetting);
#if !defined(CS_RELEASE_PROFILE)
		Testing::RegisterExitReport([] { LogStats(); });
#endif
		logger::info("[ORG] frame revision: declared extents, buffer contents, staged stage builds and variable changes are prepared off the render "
					 "thread and adopted whole at a frame's Begin");
	}

	namespace
	{
		std::vector<std::function<void()>>& SetupObservers()
		{
			static std::vector<std::function<void()>> s_observers;
			return s_observers;
		}
	}

	void OnSetupBuildPoint(std::function<void()> a_observe)
	{
		if (a_observe)
			SetupObservers().push_back(std::move(a_observe));
	}

	void EvaluateAtSetup(std::string_view a_point)
	{
		auto& coordinator = GetCoordinator();
		auto* host = RenderGraphRuntime::Get().Host();
		if (!coordinator.installed || !host)
			return;
		if (!FrameAnchors::IsRenderOwner())
			RenderGraph::Fatal("frame revision", fmt::format("{} evaluated the declarations on a thread that does not own rendering", a_point));
		// Copied, since an observer may add another.
		const auto observers = SetupObservers();
		for (const auto& observe : observers)
			observe();
		const auto values = Vars::Lane::Take();
		if (!values)
			return;
		const auto frame = FrameClock::BeginFrame();
		Declarations::JoinProgramsAtSetup(*values);
		const auto needs = Declarations::Evaluate(
			*values,
			[](GraphResources::Resource& a_twin, const std::array<unsigned int, 3>& a_extent, bool a_renew) {
				OnExtent(a_twin, Extent{ a_extent[0], a_extent[1], a_extent[2] }, a_renew);
			},
			[&coordinator, frame](GraphResources::StructuredBuffer& a_buffer, std::uint32_t a_elements, bool a_zero) {
				OnBufferElements(coordinator, a_buffer, a_elements, a_zero, frame);
			});
		// The setup build that follows (FrameAnchors::BuildPending) builds every stage these changed, inline, so no revision waits for them.
		const std::size_t changes = needs.size();
		const auto adopted = Declarations::AdoptAtSetup();
		logger::info("[ORG] frame revision: the declarations are evaluated at {}: {} client changes go into the setup build, {} clients adopted",
			a_point, changes, adopted);
	}

	void OnVersionsAdopted(std::function<void()> a_listener)
	{
		auto& adopted = VersionsAdopted();
		const std::lock_guard lock(adopted.mutex);
		adopted.listeners.push_back(std::move(a_listener));
	}

	void AdoptLatest()
	{
		auto& coordinator = GetCoordinator();
		// The thread that owns rendering adopts.
		if (!coordinator.installed || !FrameAnchors::IsRenderOwner())
			return;
		ZoneScopedN("CS.Frame.Revision.Adopt");
		// The frame clock moved before this Begin, so this is the frame it starts.
		const std::uint64_t frame = FrameClock::BeginFrame();
		ReleaseRetired(coordinator, frame);
		// The same snapshot, with no allocation, while no variable changed.
		auto previous = std::exchange(coordinator.variables, Vars::Lane::Take());
		if (coordinator.variables)
			coordinator.markTakenVariables.store(coordinator.variables->Serial(), std::memory_order_release);
		if (coordinator.variables != previous) {
			// The first change no revision carries yet starts the wait.
			if (previous == coordinator.startedVariables)
				coordinator.variablesFirstChange = frame;
			// A new event: drops asked again before it are not starvation.
			NoteNewInput(coordinator);
		}
		// Each source's newest fragment, or the one it hands. One recorded against the revision in preparation is held for its adoption
		// below. A source that skips this Begin leaves its fragments and its steps to a later one.
		std::array<std::optional<Fragment>, kMaxFragmentSources> taken;
		std::array<bool, kMaxFragmentSources> skipped{};
		for (std::uint32_t s = 0; s < coordinator.sourceCount; ++s) {
			auto& state = *coordinator.sources[s];
			std::optional<Fragment> given;
			const auto take = state.source.take ? state.source.take(given) : FragmentTake::Newest;
			skipped[s] = take == FragmentTake::Skip;
			if (skipped[s])
				continue;
			if (take == FragmentTake::Newest) {
				if (auto posted = state.posted.Take())
					given = std::move(*posted);
			}
			taken[s] = TakePosted(coordinator, s, std::move(given));
			// Whether its epochs ran in the last frame, so a revision with its epochs knows whether to wait for its fragment.
			state.drawing = !state.source.drawing || state.source.drawing();
		}
		if (coordinator.preparing && coordinator.preparing->done.load(std::memory_order_acquire))
			Advance(coordinator, frame);
		ReportStuck(coordinator, frame);
		// A revision of builds alone needs no lane, so it is advanced in the Begin that starts it.
		const bool idle = !coordinator.preparing;
		StartPreparation(coordinator, frame);
		if (idle && coordinator.preparing && coordinator.preparing->done.load(std::memory_order_acquire))
			Advance(coordinator, frame);
		// A fragment of the adopted frame versions is adopted alone, after any revision this Begin adopted. Then each source's step
		// after the adoption point.
		for (std::uint32_t s = 0; s < coordinator.sourceCount; ++s) {
			auto& state = *coordinator.sources[s];
			if (skipped[s])
				continue;
			AdoptAlone(coordinator, s, taken[s]);
			if (state.source.afterAdoption)
				state.source.afterAdoption();
		}
		// After any adoption, so Written sees the versions this frame binds.
		Declarations::NoteBegin(frame);
	}

	std::shared_ptr<const void> AdoptedPayload(const org::VersionedBuffer& a_buffer)
	{
		auto& coordinator = GetCoordinator();
		const std::lock_guard lock(coordinator.bufferMutex);
		const auto it = coordinator.adoptedPayloads.find(a_buffer.Key());
		return it != coordinator.adoptedPayloads.end() && !it->second.buffer.expired() ? it->second.payload : nullptr;
	}

	AdoptionMark Mark()
	{
		auto& coordinator = GetCoordinator();
		AdoptionMark mark;
		mark.running = coordinator.installed;
		mark.revision = coordinator.markRevision.load(std::memory_order_acquire);
		mark.adoptedVariables = coordinator.markAdoptedVariables.load(std::memory_order_acquire);
		mark.takenVariables = coordinator.markTakenVariables.load(std::memory_order_acquire);
		return mark;
	}

	void LogStats()
	{
		auto& coordinator = GetCoordinator();
		if (!coordinator.installed)
			return;
		const std::lock_guard lock(coordinator.statsMutex);
		const auto& w = coordinator.window;
		const auto& s = coordinator.session;
		logger::info("[ORG] frame revision: prepared {}, adopted {}, superseded {}, members per revision (max {}), recordings per revision (max {}), builds "
					 "per revision (max {}, {} in all), buffers {}, frames from first input to adoption (p50/p95/max) {}; recordings asked again {}; session: "
					 "prepared {}, adopted {}, superseded {}, members (max {}), recordings (max {}), builds (max {}, {} in all), buffers {}, input to "
					 "adoption {}, asked again {}; with variable changes {} (session {})",
			w.prepared, w.adopted, w.superseded, w.maxMembers, w.maxRecordings, w.maxBuilds, w.builds, w.buffers, Percentiles(w.inputFrames), w.askedAgain,
			s.prepared, s.adopted, s.superseded, s.maxMembers, s.maxRecordings, s.maxBuilds, s.builds, s.buffers, Percentiles(s.inputFrames),
			s.askedAgain, w.variableRevisions, s.variableRevisions);
		logger::info("[ORG] frame revision fragments: adopted alone {}, with a revision {}; dropped as stale {}, on a replaced build {}, refused {}, "
					 "superseded {}; session: alone {}, with a revision {}, dropped {}/{}/{}/{}",
			w.fragmentsAlone, w.fragmentsWithRevision, w.fragmentsDropped[0], w.fragmentsDropped[1], w.fragmentsDropped[2], w.fragmentsDropped[3], s.fragmentsAlone,
			s.fragmentsWithRevision, s.fragmentsDropped[0], s.fragmentsDropped[1], s.fragmentsDropped[2], s.fragmentsDropped[3]);
		coordinator.window = {};
		const auto recordings = EpochRecordings::Read();
		logger::info("[ORG] epoch recordings: requested {}, ready {}, dropped {} (session)", recordings.requested, recordings.ready, recordings.dropped);
		Vars::LogStats();
	}
}
