// Frame anchors: where a client's work goes this frame (Place, Stage), and why it may not draw.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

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
#include "RenderGraph/Engine/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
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

#include <DirectXTex.h>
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
		/**
		* @brief Whether a client's work that the schedule leaves out may lag rather than never draw. Under the lock, render owner.
		* False when every stage holding it runs its current description on a build without the client and no such build is coming.
		* A client no stage holds is not this rule's (true).
		*/
		bool MayLag(State& a_state, Client& a_client)
		{
			if (WaitsToJoin(a_state, a_client))
				return true;
			const auto& frame = Driver::Current();
			bool held = false;
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				if (!a_state.declaredEpochs[d] || !ClientHolds(a_client, d))
					continue;
				held = true;
				if (a_state.host->StagedGeneration(EpochOfDeclared(d)) != 0 || !WindowOpen(a_state, d) || !a_state.frameRecording[d])
					return true;
				// A build asked for by the stage's key (absent passes) and not in place yet.
				const auto& use = a_state.keyUse[d];
				const auto builtKey = a_state.declaredKeys[d].load(std::memory_order_acquire);
				if (use.requestedSerial && (!builtKey || builtKey->serial < use.requestedSerial))
					return true;
				// A lagging schedule: the frame's own description is being recorded.
				if (!(frame.Segment(static_cast<SegmentId>(d)) == a_state.frameWanted[d]))
					return true;
				const auto& built = a_state.frameBuilt[d];
				if (built && built->HoldsDesc(a_client.desc))
					return true;
			}
			return !held;
		}

		/** @brief The steps of a_declared at a_anchor, a bit per step. Every step for Count. */
		StepMask StepsAtAnchor(std::uint32_t a_declared, Anchor a_anchor)
		{
			StepMask mask = 0;
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if (a_anchor == Anchor::Count || declaredInfo[a_declared].steps[k].anchor == a_anchor)
					mask |= StepMask{ 1 } << k;
			return mask;
		}

		/** @brief Whether a step of a_declared at a_anchor holds the client. Any anchor for Count. */
		bool StepAtHolds(std::uint32_t a_declared, Anchor a_anchor, const ClientDesc& a_client)
		{
			for (std::uint32_t k = 0; k < declaredInfo[a_declared].stepCount; ++k)
				if ((a_anchor == Anchor::Count || declaredInfo[a_declared].steps[k].anchor == a_anchor) && StepHolds(declaredInfo[a_declared].steps[k], a_client))
					return true;
			return false;
		}

		/**
		* @brief Fills a placement whose stage is found: built, draws, generation and reason. Under the lock.
		* The schedule's registration matches as a run's commit does (SameClient).
		*/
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
			const auto built = last ? last : a_state.declaredSnapshots[a_declared].load(std::memory_order_acquire);
			const auto* held = built ? built->ClientOf(*a_client.desc) : nullptr;
			a_place.built = held && SameClient(*held, a_client.desc);
			bool inSchedule = false;
			if (fields.declared && last) {
				// Ids are unique in a snapshot, so the client's position in the segment is found by its id.
				const auto& clients = SegmentClients(*last, a_declared);
				const auto& byId = last->segmentById[a_declared];
				if (const auto found = byId.find(a_client.desc->id); found != byId.end()) {
					const std::size_t i = found->second;
					if (i < RenderGraph::Frame::kSegmentClients && SameClient(clients[i], a_client.desc) &&
						(last->segmentClientSteps[a_declared][i] & StepsAtAnchor(a_declared, a_anchor)) != 0) {
						inSchedule = true;
						a_place.draws = (fields.clientsOn >> i & 1u) != 0;
						a_place.generation = clients[i]->generation;
					}
				}
			}
			a_place.reason = a_place.draws ? Reason::None : inSchedule ? Reason::Off : MayLag(a_state, a_client) ? Reason::Behind : Reason::Missing;
		}
	}

	Placement Stage(std::uint32_t a_segment)
	{
		Placement out;
		if (!RenderGraph::Engine::GraphMode() || !IsRenderOwner() || a_segment >= kDeclared)
			return out;
		auto lock = Guard();
		const auto& state = Anchors();
		if (WindowOpen(state, a_segment)) {
			out.stage = a_segment;
			out.reason = Reason::None;
			return out;
		}
		const auto& frame = Driver::Current();
		const auto& fields = frame.Segment(static_cast<SegmentId>(a_segment));
		if (state.declaredEpochs[a_segment] && fields.declared && !fields.graph && state.endedFrame[a_segment] != frame.frame) {
			out.stage = a_segment;
			out.reason = Reason::Absent;
		}
		return out;
	}

	const char* ReasonName(Reason a_reason)
	{
		switch (a_reason) {
		case Reason::None:
			return "none";
		case Reason::NoGraph:
			return "no graph";
		case Reason::Unregistered:
			return "unregistered";
		case Reason::NoStage:
			return "no stage";
		case Reason::Passed:
			return "stage passed";
		case Reason::Absent:
			return "stage absent";
		case Reason::Behind:
			return "behind";
		case Reason::Off:
			return "off";
		case Reason::Missing:
			return "missing";
		}
		return "unknown";
	}

	Placement Place(std::string_view a_id, Anchor a_anchor)
	{
		Placement place;
		auto& state = Anchors();
		if (!state.host || !IsRenderOwner() || !RenderGraphRuntime::Get().IsActive()) {
			place.reason = Reason::NoGraph;
			return place;
		}
		auto lock = Guard();
		auto* client = FindClient(state, a_id);
		if (!client) {
			place.reason = Reason::Unregistered;
			return place;
		}
		const auto& frame = Driver::Current();
		const std::uint32_t index = IndexOf(a_anchor);
		if (a_anchor == Anchor::Count) {
			// Any open stage that holds the client, one whose built graph holds the registration first.
			std::uint32_t found = kDeclared;
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				if (!state.declaredEpochs[d] || !ClientHolds(*client, d) || !WindowOpen(state, d))
					continue;
				// A client only at world steps that are closed now is not the stage's.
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
			place.reason = MayLag(state, *client) ? Reason::NoStage : Reason::Missing;
			return place;
		}
		if (index >= kAnchors)
			return place;
		// An anchor a stage holds wholly: that stage, whenever the anchor fires, unless it ended this frame or this frame kind lacks it.
		if (const auto declared = DeclaredOfAnchor(state, index); declared < kDeclared) {
			const auto& fields = frame.Segment(static_cast<SegmentId>(declared));
			if (!fields.declared)
				return place;
			// The anchor is at world steps that are closed now: outside world frames as in a kind without the stage, after the world's part
			// as a stage that passed.
			if (const auto closed = ClosedSteps(state, declared); closed && !(StepsAtAnchor(declared, a_anchor) & ~closed)) {
				if (!WorldStepsEnded(state, declared))
					return place;
				place.stage = declared;
				place.reason = Reason::Passed;
				return place;
			}
			if (state.endedFrame[declared] == frame.frame) {
				place.stage = declared;
				place.reason = Reason::Passed;
				// Work queued before the next Begin, such as a Bink tick, asks whether the stage's last build holds the client.
				const auto& last = state.frameBuilt[declared];
				const auto built = last ? last : state.declaredSnapshots[declared].load(std::memory_order_acquire);
				const auto* held = built ? built->ClientOf(*client->desc) : nullptr;
				place.built = held && SameClient(*held, client->desc);
				return place;
			}
			PlaceInStage(state, *client, declared, a_anchor, place);
			return place;
		}
		// A shared anchor: the open stage whose step takes the anchor's taps now and holds the client.
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!WindowOpen(state, d))
				continue;
			for (std::uint32_t k = 0; k < declaredInfo[d].stepCount; ++k)
				if (declaredInfo[d].steps[k].anchor == a_anchor && StepTakesTaps(state, d, k) && (client->steps[d] >> k & 1u)) {
					PlaceInStage(state, *client, d, a_anchor, place);
					return place;
				}
		}
		// A declared stage with no schedule yet that holds the client at the anchor owns the work. It lags until the first schedule.
		bool steps = false, ended = true;
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			const auto& fields = frame.Segment(static_cast<SegmentId>(d));
			if (!state.declaredEpochs[d] || !fields.declared || !StepAtHolds(d, a_anchor, *client->desc))
				continue;
			bool stageEnded = state.endedFrame[d] == frame.frame;
			// Only closed world steps hold the client here: outside world frames as in a kind without them, after the world's part as ended.
			if (const auto closed = ClosedSteps(state, d); closed && !(client->steps[d] & StepsAtAnchor(d, a_anchor) & ~closed)) {
				if (!WorldStepsEnded(state, d))
					continue;
				stageEnded = true;
			}
			steps = true;
			ended = ended && stageEnded;
			if (!fields.graph && !stageEnded) {
				place.stage = d;
								place.reason = Reason::Absent;
				return place;
			}
		}
		// Every stage with a step here holding the client ended this frame, such as a menu scene's tonemap after the post stage.
		place.reason = steps && ended ? Reason::Passed : Reason::NoStage;
		return place;
	}
}
