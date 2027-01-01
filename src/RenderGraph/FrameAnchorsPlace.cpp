// Frame anchors: where a client's work goes this frame, and why it may not draw.

#include "RenderGraph/FrameAnchorsInternal.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		/**
		 * @brief Whether a client the schedule leaves out may only lag. False when every stage holding it runs its current description on a build
		 * without it and no such build is coming. Under the lock, render owner.
		 */
		bool MayLag(State& a_state, Client& a_client)
		{
			if (WaitsToJoin(a_state, a_client))
				return true;
			const auto& frame = Driver::Current();
			bool held = false;
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				if (!ClientHolds(a_client, d))
					continue;
				held = true;
				if (a_state.host->StagedGeneration(EpochOfDeclared(d)) != 0 || !WindowOpen(a_state, d) || !a_state.frameRecording[d])
					return true;
				// The build with the stage's new key is not in place yet.
				const auto& use = a_state.keyUse[d];
				const auto attached = a_state.attachedBuilds[d].load(std::memory_order_acquire);
				if (use.requestedSerial && (!attached || !attached->key || attached->key->serial < use.requestedSerial))
					return true;
				// The frame's own description is still being recorded.
				if (!(frame.Segment(static_cast<SegmentId>(d)) == a_state.frameWanted[d]))
					return true;
				const auto& built = a_state.frameBuilt[d];
				if (built && built->HoldsDesc(a_client.desc))
					return true;
			}
			return !held;
		}

		/** @brief a_declared's steps at a_anchor, a bit each. Every step for Count. */
		StepMask StepsAtAnchor(std::uint32_t a_declared, Anchor a_anchor)
		{
			StepMask mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (a_anchor == Anchor::Count || declaredInfo[a_declared].steps[k].anchor == a_anchor)
					mask |= StepMask{ 1 } << k;
			return mask;
		}

		/** @brief Whether the stage's last build holds the client's registration. Under the lock. */
		bool LastBuildHolds(const State& a_state, const Client& a_client, std::uint32_t a_declared)
		{
			auto built = a_state.frameBuilt[a_declared];
			if (!built)
				if (const auto attached = a_state.attachedBuilds[a_declared].load(std::memory_order_acquire))
					built = attached->snapshot;
			const auto* held = built ? built->ClientOf(*a_client.desc) : nullptr;
			return held && SameClient(*held, a_client.desc);
		}

		/** @brief Fills a placement whose stage is found, matching registrations as a run's commit does. Under the lock. */
		void PlaceInStage(State& a_state, Client& a_client, std::uint32_t a_declared, Anchor a_anchor, Placement& a_place)
		{
			const auto& frame = Driver::Current();
			const auto& fields = frame.Segment(static_cast<SegmentId>(a_declared));
			a_place.stage = a_declared;
			if (!fields.graph) {
				a_place.reason = Reason::Absent;
				return;
			}
			const auto& last = a_state.frameBuilt[a_declared];
			a_place.built = LastBuildHolds(a_state, a_client, a_declared);
			bool inSchedule = false;
			if (fields.declared && last) {
				const auto& clients = SegmentClients(*last, a_declared);
				const auto& byId = last->segmentById[a_declared];
				if (const auto found = byId.find(a_client.desc->id); found != byId.end()) {
					const std::size_t i = found->second;
					if (i < RenderGraph::Frame::kSegmentClients && SameClient(clients[i], a_client.desc) &&
						(last->segmentClientSteps[a_declared][i] & StepsAtAnchor(a_declared, a_anchor)) != 0) {
						inSchedule = true;
						a_place.draws = (fields.clientsOn >> i & 1u) != 0;
						a_place.generation = clients[i]->generation;
						if (a_place.draws)
							a_place.state = clients[i]->state;
					}
				}
			}
			a_place.reason = a_place.draws ? Reason::None : inSchedule            ? Reason::Off :
			                                            MayLag(a_state, a_client) ? Reason::Behind :
			                                                                        Reason::Missing;
		}
	}

	Placement Stage(std::uint32_t a_segment)
	{
		if (!IsRenderOwner() || a_segment >= kDeclared)
			return {};
		auto lock = Guard();
		const auto& state = Anchors();
		if (WindowOpen(state, a_segment))
			return { .stage = a_segment, .reason = Reason::None };
		const auto& frame = Driver::Current();
		const auto& fields = frame.Segment(static_cast<SegmentId>(a_segment));
		if (fields.declared && !fields.graph && state.endedFrame[a_segment] != frame.frame)
			return { .stage = a_segment, .reason = Reason::Absent };
		return {};
	}

	const char* ReasonName(Reason a_reason)
	{
		static constexpr const char* kReasons[] = { "none", "no graph", "unregistered", "no stage", "stage passed", "stage absent", "behind", "off", "missing" };
		static_assert(std::size(kReasons) == static_cast<std::size_t>(Reason::Missing) + 1);
		const auto index = static_cast<std::size_t>(a_reason);
		return index < std::size(kReasons) ? kReasons[index] : "unknown";
	}

	Placement Place(std::string_view a_id, Anchor a_anchor)
	{
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner() || !RenderGraphRuntime::Get().IsActive())
			return { .reason = Reason::NoGraph };
		auto lock = Guard();
		auto* client = FindClient(state, a_id);
		if (!client)
			return { .reason = Reason::Unregistered };
		Placement place;
		const auto& frame = Driver::Current();
		const std::uint32_t index = IndexOf(a_anchor);
		if (a_anchor == Anchor::Count) {
			// Any open stage that holds the client, preferably with it in the built graph.
			std::uint32_t found = kDeclared;
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				if (!ClientHolds(*client, d) || !WindowOpen(state, d))
					continue;
				// Not at world steps that are closed now.
				if (const auto closed = ClosedSteps(state, d); closed && !(client->steps[d] & ~closed))
					continue;
				const auto& built = state.frameBuilt[d];
				const bool holds = built && built->HoldsDesc(client->desc);
				if (found == kDeclared || holds)
					found = d;
				if (holds)
					break;
			}
			if (found < kDeclared) {
				PlaceInStage(state, *client, found, a_anchor, place);
				return place;
			}
			return { .reason = MayLag(state, *client) ? Reason::NoStage : Reason::Missing };
		}
		if (index >= kAnchors)
			return place;
		// A stage holds the anchor wholly.
		if (const auto declared = DeclaredOfAnchor(index); declared < kDeclared) {
			const auto& fields = frame.Segment(static_cast<SegmentId>(declared));
			if (!fields.declared)
				return place;
			// Closed world steps: absent outside world frames, passed after the world's part.
			if (const auto closed = ClosedSteps(state, declared); closed && !(StepsAtAnchor(declared, a_anchor) & ~closed)) {
				if (!WorldStepsEnded(state, declared))
					return place;
				return { .stage = declared, .reason = Reason::Passed };
			}
			// Work queued before the next Begin, such as a Bink tick, asks whether the last build holds the client.
			if (state.endedFrame[declared] == frame.frame)
				return { .stage = declared, .reason = Reason::Passed, .built = LastBuildHolds(state, *client, declared) };
			PlaceInStage(state, *client, declared, a_anchor, place);
			return place;
		}
		// A shared anchor: the open stage whose step takes its taps now and holds the client.
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!WindowOpen(state, d))
				continue;
			for (std::uint32_t k = 0; k < declaredInfo[d].stepCount; ++k)
				if (declaredInfo[d].steps[k].anchor == a_anchor && StepTakesTaps(state, d, k) && (client->steps[d] >> k & 1u)) {
					PlaceInStage(state, *client, d, a_anchor, place);
					return place;
				}
		}
		// A stage with no schedule yet owns the work, which lags until the first one.
		bool steps = false, ended = true;
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			const auto& fields = frame.Segment(static_cast<SegmentId>(d));
			if (!fields.declared || !(client->steps[d] & StepsAtAnchor(d, a_anchor)))
				continue;
			bool stageEnded = state.endedFrame[d] == frame.frame;
			// Closed world steps, as above.
			if (const auto closed = ClosedSteps(state, d); closed && !(client->steps[d] & StepsAtAnchor(d, a_anchor) & ~closed)) {
				if (!WorldStepsEnded(state, d))
					continue;
				stageEnded = true;
			}
			steps = true;
			ended = ended && stageEnded;
			if (!fields.graph && !stageEnded)
				return { .stage = d, .reason = Reason::Absent };
		}
		// Ended this frame, such as a menu scene's tonemap after the post stage.
		return { .reason = steps && ended ? Reason::Passed : Reason::NoStage };
	}
}
