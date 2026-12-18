// The diagnostic capture's record of the LOD gates. See LodGateTrace.h.

#include "Features/DrawcallLimitFix/Features/Lod/LodGateTrace.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodGateComponent.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <map>
#include <mutex>

namespace DCLF::Features::Lod::Gates::Trace
{
	namespace
	{
		// More gates than a window opens, even while the player flies.
		constexpr std::size_t kMaxGates = 4096;

		struct Row
		{
			std::uint64_t openNs = 0, flipNs = 0, retiredNs = 0;
			bool flipped = false, retired = false, forced = false;
			std::uint32_t incomingRoots = 0, outgoingRoots = 0, incomingGeometries = 0, outgoingGeometries = 0;
			std::uint32_t pending = 0, unmirrored = 0;
			std::uint32_t maxPending = 0;
		};

		struct State
		{
			std::mutex mutex;
			std::uint64_t startNs = 0, endNs = 0;
			std::map<std::uint64_t, Row> gates;  // by token, which is the order they opened in
			std::uint64_t dropped = 0;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		double Ms(std::uint64_t a_from, std::uint64_t a_to) { return a_from && a_to > a_from ? static_cast<double>(a_to - a_from) * 1e-6 : 0.0; }

		/** @brief Milliseconds from the window's start, negative before it. */
		double WindowMs(const State& a_state, std::uint64_t a_ns)
		{
			return static_cast<double>(static_cast<std::int64_t>(a_ns - a_state.startNs)) * 1e-6;
		}

		// With the mutex held.
		Row* RowOf(State& a_state, std::uint64_t a_token)
		{
			if (const auto it = a_state.gates.find(a_token); it != a_state.gates.end())
				return &it->second;
			if (a_state.gates.size() >= kMaxGates) {
				++a_state.dropped;
				return nullptr;
			}
			return &a_state.gates[a_token];
		}
	}

	void Begin()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.gates.clear();
		state.dropped = 0;
		state.startNs = GateNowNs();
		state.endNs = 0;
		Detail::recording.store(true, std::memory_order_release);
	}

	void NoteGate(std::uint64_t a_token, const LodGate& a_gate)
	{
		if (!Active())
			return;
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		auto* row = RowOf(state, a_token);
		if (!row)
			return;
		row->openNs = a_gate.stampNs;
		row->flipped = a_gate.state == LodGate::State::Flipped;
		row->flipNs = a_gate.flipNs;
		row->incomingRoots = static_cast<std::uint32_t>(a_gate.incoming.size());
		row->outgoingRoots = static_cast<std::uint32_t>(a_gate.outgoing.size());
		row->incomingGeometries = static_cast<std::uint32_t>(a_gate.incomingGeometries.size());
		row->outgoingGeometries = static_cast<std::uint32_t>(a_gate.outgoingGeometries.size());
		row->pending = a_gate.pending;
		row->unmirrored = a_gate.unmirrored;
		row->maxPending = std::max(row->maxPending, a_gate.pending);
	}

	void NoteRetired(std::uint64_t a_token, bool a_forced)
	{
		if (!Active())
			return;
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (auto* row = RowOf(state, a_token)) {
			row->retired = true;
			row->forced = a_forced;
			row->retiredNs = GateNowNs();
		}
	}

	GateView View(std::uint64_t a_token)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		const auto it = state.gates.find(a_token);
		if (it == state.gates.end())
			return {};
		const auto& row = it->second;
		GateView out;
		out.known = true;
		out.retired = row.retired;
		out.forced = row.forced;
		out.flipped = row.flipped;
		out.open = !row.retired && !row.flipped;
		out.ageMs = Ms(row.openNs, row.flipped ? row.flipNs : row.retired ? row.retiredNs : state.endNs);
		out.pending = row.pending;
		out.unmirrored = row.unmirrored;
		return out;
	}

	std::string End()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (!Detail::recording.exchange(false, std::memory_order_acq_rel))
			return {};
		state.endNs = GateNowNs();
		std::string out =
			"token,state,opened_ms,flipped_ms,retired_ms,open_for_ms,incoming_roots,outgoing_roots,incoming_geometries,outgoing_geometries,pending,"
			"most_pending,unmirrored\n";
		for (const auto& [token, row] : state.gates) {
			const char* name = row.retired ? (row.forced ? (row.flipped ? "forced after its flip" : "forced open") : "retired") : row.flipped ? "flipped" : "open";
			const auto at = [&](std::uint64_t a_ns) { return a_ns ? fmt::format("{:.1f}", WindowMs(state, a_ns)) : std::string(); };
			out += fmt::format("{},{},{},{},{},{:.1f},{},{},{},{},{},{},{}\n", token, name, at(row.openNs), row.flipped ? at(row.flipNs) : std::string(), at(row.retiredNs),
				Ms(row.openNs, row.flipped ? row.flipNs : row.retired ? row.retiredNs : state.endNs), row.incomingRoots, row.outgoingRoots, row.incomingGeometries,
				row.outgoingGeometries, row.pending, row.maxPending, row.unmirrored);
		}
		if (state.dropped)
			out += fmt::format("# {} gates past capacity were left out\n", state.dropped);
		return out;
	}
}
