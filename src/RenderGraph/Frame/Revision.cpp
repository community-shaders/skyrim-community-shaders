// The frame revision's install, its evaluation at setup, and its adoption at each frame's Begin.
#include "RenderGraph/Frame/RevisionInternal.h"

namespace RenderGraph::Frame::Revision
{
	namespace detail
	{
		VersionsAdoptedListeners& VersionsAdopted()
		{
			static VersionsAdoptedListeners s_listeners;
			return s_listeners;
		}

		Coordinator& GetCoordinator()
		{
			// Never destroyed: a worker may still finish a preparation during process teardown.
			static auto* coordinator = new Coordinator;
			return *coordinator;
		}

		std::string ExtentText(const Extent& a_extent)
		{
			return a_extent[2] > 1 ? fmt::format("{}x{}x{}", a_extent[0], a_extent[1], a_extent[2]) : fmt::format("{}x{}", a_extent[0], a_extent[1]);
		}
	}

	void Install()
	{
		auto& coordinator = GetCoordinator();
		coordinator.installed = true;
		CS::SettingRegistry::StartAdopting();
		logger::info(
			"[ORG] frame revision: declared extents, buffer contents, staged stage builds and variable changes are prepared off the render "
			"thread and adopted whole at a frame's Begin");
	}

	void EvaluateAtSetup(std::string_view a_point)
	{
		auto& coordinator = GetCoordinator();
		auto* host = RenderGraphRuntime::Get().Host();
		if (!coordinator.installed || !host)
			return;
		if (!FrameAnchors::IsRenderOwner())
			RenderGraph::Fatal("frame revision", fmt::format("{} evaluated the declarations on a thread that does not own rendering", a_point));
		const auto values = Vars::Lane::Take();
		if (!values)
			return;
		Declarations::JoinProgramsAtSetup(*values);
		const auto needs = Declarations::Evaluate(*values, &OnExtent);
		const auto adopted = Declarations::AdoptAtSetup();
		logger::info("[ORG] frame revision: the declarations are evaluated at {}: {} client changes go into the setup build, {} clients adopted",
			a_point, needs.size(), adopted);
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
		if (!coordinator.installed || !FrameAnchors::IsRenderOwner())
			return;
		ZoneScopedN("CS.Frame.Revision.Adopt");
		// The frame clock moved before this Begin.
		const std::uint64_t frame = FrameClock::BeginFrame();
		ForgetReleased(coordinator);
		auto previous = std::exchange(coordinator.variables, Vars::Lane::Take());  // the same snapshot while no variable changed
		if (coordinator.variables)
			coordinator.markTakenVariables.store(coordinator.variables->Serial(), std::memory_order_release);
		if (coordinator.variables != previous)
			NoteNewInput(coordinator);  // drops asked again before it are not starvation
		// A fragment recorded against the revision in preparation is held for its adoption. A source that skips this Begin keeps its fragment.
		FragmentOffer offer;
		if (coordinator.source) {
			auto& state = *coordinator.source;
			// Also at a Begin the source skips, so a load that follows a world frame does not leave a revision waiting for a fragment.
			state.drawing = !state.source.drawing || state.source.drawing();
			offer = state.source.atBegin();
			HoldForRevision(coordinator, offer.fragment);
		}
		if (coordinator.preparing && coordinator.preparing->done.load(std::memory_order_acquire))
			Advance(coordinator, frame);
		ReportStuck(coordinator, frame);
		// A revision of builds alone makes no versions, so it can finish in the Begin that starts it.
		const bool idle = !coordinator.preparing;
		StartPreparation(coordinator, frame);
		if (idle && coordinator.preparing && coordinator.preparing->done.load(std::memory_order_acquire))
			Advance(coordinator, frame);
		// A fragment of the adopted versions is adopted alone, after any revision.
		if (offer.runs) {
			AdoptAlone(coordinator, offer.fragment);
			if (coordinator.source->source.afterAdoption)
				coordinator.source->source.afterAdoption();
		}
		Declarations::NoteBegin();
	}

	AdoptionMark Mark()
	{
		auto& coordinator = GetCoordinator();
		return { .running = coordinator.installed,
			.revision = coordinator.markRevision.load(std::memory_order_acquire),
			.adoptedVariables = coordinator.markAdoptedVariables.load(std::memory_order_acquire),
			.takenVariables = coordinator.markTakenVariables.load(std::memory_order_acquire) };
	}

}
