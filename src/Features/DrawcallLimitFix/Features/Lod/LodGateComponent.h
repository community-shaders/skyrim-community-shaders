#pragma once

// The scene side of the LOD gates (LodGates.h), as a coordinator component.

#include "Features/DrawcallLimitFix/Features/Lod/LodGates.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Scene/Model/Tables.h"  // kNoObjectSlot

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Features::Lod::Gates
{
	/** @brief Set at install. */
	inline Api::CoordinatorComponentId component;
	inline Api::EngineChannelId channel;

	/** @brief A span of Util::ClockNs in ms (0 without a start). */
	inline double GateMs(std::int64_t a_from, std::int64_t a_to)
	{
		return a_from && a_to > a_from ? static_cast<double>(a_to - a_from) / 1.0e6 : 0.0;
	}

	/** @brief Published as the component's delta. The frame that installs that publication passes it on to the engine side. */
	struct GateFlip
	{
		std::uint64_t token = 0;
	};

	inline constexpr std::uint8_t kGateIncoming = 1, kGateOutgoing = 2;
	struct LodGate
	{
		enum class State : std::uint8_t
		{
			Open,     // incoming not in the set, outgoing still members
			Flipped,  // incoming applied, outgoing held out. The marks stay until the engine side has shown the one and released the other
		};
		State state = State::Open;
		std::vector<const void*> incoming, outgoing;  // root keys, minus those detached since
		ankerl::unordered_dense::set<RE::BSGeometry*> incomingGeometries, outgoingGeometries;
		std::uint32_t pending = 0;     // incoming geometries neither whole members nor ineligible
		std::uint32_t unmirrored = 0;  // incoming roots or nodes under them without a mirror record
		std::int64_t stampNs = 0;
	};
	struct GateTag
	{
		std::uint64_t token = 0;
		std::uint8_t side = 0;
	};
	struct GateStats
	{
		std::uint64_t opened = 0, flipped = 0, forced = 0;
	};

	/** @brief Scene lane only. */
	struct GateState
	{
		ankerl::unordered_dense::map<std::uint64_t, LodGate> lodGates;
		// The gates' roots live in the coordinator's marks. Tags are erased with their tracked entry.
		ankerl::unordered_dense::map<const RE::BSGeometry*, GateTag> gateTags;
		std::vector<const void*> gateEntries;             // scratch, reused by each walk
		std::vector<LodGates::Outcome> gateOutcomesHeld;  // taken, not applied yet
		GateStats gateStats;
	};

	/** @brief Ready means ineligible by a verdict since it was tagged, or every slot of it whole. */
	template <class ObservedOf>
	bool GeometryReady(const void* a_geometry, const Api::TrackedState& a_entry, ObservedOf&& a_observedOf)
	{
		if (a_entry.leafWaiting || !a_entry.classified)
			return false;
		// No slot and no reason means the verdict has not been written yet.
		if (a_entry.slot == kNoObjectSlot && a_entry.layerSlot == kNoObjectSlot)
			return a_entry.reason != 0;
		for (const std::uint32_t slot : { a_entry.slot, a_entry.layerSlot })
			if (slot != kNoObjectSlot)
				if (const Api::ObservedState observed = a_observedOf(slot); observed.geometry != a_geometry || !observed.ready)
					return false;
		return true;
	}

	void RegisterGates(Api::InstallContext& a_context);

	std::shared_ptr<void> MakeState();
	/** @brief A gate event opens its gate. It arrives in stack order, after its incoming blocks attached. */
	void ApplyGateEvent(const Api::CoordinatorComponentContext& a_context, Api::EngineChannelId a_channel, const Api::Stacked& a_event);
	void RootDetached(const Api::CoordinatorComponentContext& a_context, const void* a_key, const Api::Mark& a_mark);
	/** @brief For a newly tracked geometry under one of the gates' roots. */
	void UnderMark(const Api::CoordinatorComponentContext& a_context, const void* a_geometry, const Api::Mark& a_mark);
	/** @brief Flips every open gate that is ready, and publishes each flip as a GateFlip delta in this commit. */
	void Settle(const Api::CoordinatorComponentContext& a_context, bool a_live);
	/** @brief Runs before the pass's events are collected. */
	void Take(const Api::CoordinatorComponentContext& a_context);
	void ApplyOutcomes(const Api::CoordinatorComponentContext& a_context);
	void Forgot(const Api::CoordinatorComponentContext& a_context, const void* a_entry);

	struct GateWait
	{
		bool open = false;  // otherwise it has flipped or is gone
		double openMs = 0.0;
		std::string waitsFor;  // the incoming geometries that are not ready, counted by reason
	};
	/** @brief Scene lane, from any component's hook. For the capture of the water shapes. */
	GateWait WaitOf(const Api::CoordinatorComponentContext& a_context, std::uint64_t a_token);

	/** @brief Empty while nothing happened. */
	void GateLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text);
}
