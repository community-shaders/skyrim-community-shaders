// What the LOD gates report, on the scene lane.

#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "Utils/Clocks.h"

#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace DCLF::Features::Lod::Gates
{
	GateWait WaitOf(const Api::CoordinatorComponentContext& a_context, std::uint64_t a_token)
	{
		const auto& state = *static_cast<const GateState*>(a_context.StateOf(component).get());
		const auto it = state.lodGates.find(a_token);
		if (it == state.lodGates.end() || it->second.state != LodGate::State::Open)
			return {};
		const auto& gate = it->second;
		std::map<std::string_view, std::uint32_t> reasons;
		if (gate.unmirrored)
			reasons["root or node without a record"] = gate.unmirrored;
		for (const auto* geometry : gate.incomingGeometries) {
			const Api::TrackedState entry = a_context.TrackedStateOf(geometry);
			if (GeometryReady(geometry, entry, [&](std::uint32_t a_slot) { return a_context.ObservedSlot(a_slot); }))
				continue;
			++reasons[entry.leafWaiting || !entry.classified                          ? "unclassified" :
					  entry.slot == kNoObjectSlot && entry.layerSlot == kNoObjectSlot ? "no slot" :
					  entry.waiting                                                   ? kSetWaits[static_cast<std::size_t>(entry.waitWhy)].name :
					  !entry.resident                                                 ? "not resident" :
																						"a phase or its layer"];
		}
		GateWait wait{ .open = true, .openMs = GateMs(gate.stampNs, Util::ClockNs()) };
		for (const auto& [reason, count] : reasons)
			wait.waitsFor += fmt::format("{}{} {}", wait.waitsFor.empty() ? "" : "; ", reason, count);
		return wait;
	}

	void GateLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text)
	{
		auto& state = a_context.State<GateState>();
		const LodGate* oldest = nullptr;
		std::uint32_t open = 0;
		for (const auto& [token, gate] : state.lodGates) {
			if (gate.state != LodGate::State::Open)
				continue;
			++open;
			if (!oldest || gate.stampNs < oldest->stampNs)
				oldest = &gate;
		}
		const auto stats = std::exchange(state.gateStats, {});
		if (!open && !stats.opened && !stats.flipped && !stats.forced)
			return;
		a_text += fmt::format("[DCLF] LOD gates: {} opened, {} flipped, {} forced; now {} open", stats.opened, stats.flipped, stats.forced, open);
		if (oldest)
			a_text += fmt::format(", the oldest for {:.1f} ms: it waits for {} geometries, {} roots or nodes without a record{}",
				GateMs(oldest->stampNs, Util::ClockNs()), oldest->pending, oldest->unmirrored,
				oldest->incoming.empty() ? ", and has lost every incoming root" : "");
		a_text += '\n';
	}
}
