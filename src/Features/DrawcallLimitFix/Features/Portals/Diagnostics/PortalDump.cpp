// CS_DCLF_PORTAL_DUMP: the main camera's walk written out, with the engine's own walk beside it. Render thread, in Build.
// Every line starts "[DCLF] portal dump <frame>:". The walk's lines come first, in the order the walk ran. Then the occluders,
// every program against the engine's visibility map, and the stream, records and plane sets of program 1 and the start rooms.
// The engine's map and the shapes' engine state are this update's only while the engine's walk runs (guest, d3d11).

#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace DCLF
{
	namespace
	{
		using namespace PortalShapes;
		using DumpOp = PortalModel::Op;
		using DumpSet = PortalModel::PlaneSet;

		// List process 0's BSPortalGraphEntry and its BSCompoundFrustum, as the engine's walk leaves them.
		constexpr std::size_t kDumpProcessEntry = 0x30190;
		constexpr std::size_t kDumpEntryAccum = 0x18, kDumpEntryAccumSize = 0x28, kDumpEntryCameraRoom = 0x30, kDumpEntryMapCapacity = 0x44,
							  kDumpEntryMapEntries = 0x60, kDumpEntryUnbound = 0x68, kDumpEntryVisibleUnbound = 0x130;
		constexpr std::size_t kDumpFrustumSets = 0x0, kDumpFrustumOps = 0x18, kDumpFrustumFreePlane = 0xB8, kDumpFrustumFreeOp = 0xBC,
							  kDumpFrustumSkipView = 0xC4;
		// A shape's per-frame state and its edge flags, which the engine's tests write.
		constexpr std::size_t kDumpShapeState = 0x40, kDumpShapeFlags = 0xF0;
		constexpr std::uint64_t kDumpPeriod = 300;

		/** @brief The engine's list process 0 portal entry, or null. */
		const std::byte* DumpEngineEntry()
		{
			auto** processes = Engine::Global<RE::NiCullingProcess**>(Engine::Address::kListProcesses);
			return processes && processes[0] ? At<const std::byte*>(processes[0], kDumpProcessEntry) : nullptr;
		}

		/** @brief A token stream in short form: "&(" AND, "|(" OR, ")" close, "P3" a portal test on set 3, "O3" an occluder test. */
		std::string DumpTokens(const DumpOp* a_ops, std::uint32_t a_count)
		{
			std::string out;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				const std::uint32_t w = a_ops[i].word;
				if (!out.empty())
					out += ' ';
				if (w == PortalModel::kAnd)
					out += "&(";
				else if (w == PortalModel::kOr)
					out += "|(";
				else if (w == PortalModel::kClose)
					out += ")";
				else if (PortalModel::IsTest(w) && i + 1 < a_count) {
					out += fmt::format("{}{}", w == PortalModel::kPortalTest ? 'P' : 'O', a_ops[i + 1].word);
					++i;
				} else
					out += fmt::format("?{}", w);
			}
			return out;
		}

		/** @brief A set's active planes: "mask 0x3d: 0 (nx ny nz d) 2 (...)". */
		std::string DumpSetText(const DumpSet& a_set)
		{
			std::string out = fmt::format("mask {:#x}", a_set.mask);
			for (std::uint32_t p = 0; p < 6; ++p)
				if ((a_set.mask >> p) & 1)
					out += fmt::format(" {} ({:.4f} {:.4f} {:.4f} {:.1f})", p, a_set.plane[p][0], a_set.plane[p][1], a_set.plane[p][2], a_set.plane[p][3]);
			return out;
		}

		/** @brief Whether two sets agree: the mask exactly, the active planes within rounding. */
		bool DumpSetsAgree(const DumpSet& a_a, const DumpSet& a_b)
		{
			if (a_a.mask != a_b.mask)
				return false;
			for (std::uint32_t p = 0; p < 6; ++p)
				if ((a_a.mask >> p) & 1)
					for (std::uint32_t c = 0; c < 4; ++c)
						if (!ShadowCameras::Close(a_a.plane[p][c], a_b.plane[p][c]))
							return false;
			return true;
		}

		/** @brief An engine BSCompoundFrustum's counts and arrays. */
		struct DumpEngineProgram
		{
			const DumpOp* ops = nullptr;
			const DumpSet* sets = nullptr;
			std::uint32_t freeOp = 0, freePlane = 0;
			bool skipView = false;
		};
		DumpEngineProgram DumpReadEngine(const std::byte* a_frustum)
		{
			DumpEngineProgram e;
			e.ops = At<const DumpOp*>(a_frustum, kDumpFrustumOps);
			e.sets = At<const DumpSet*>(a_frustum, kDumpFrustumSets);
			e.freeOp = At<std::uint32_t>(a_frustum, kDumpFrustumFreeOp);
			e.freePlane = At<std::uint32_t>(a_frustum, kDumpFrustumFreePlane);
			e.skipView = At<std::uint8_t>(a_frustum, kDumpFrustumSkipView) != 0;
			// A frustum the engine never grew has no arrays.
			if (!e.ops)
				e.freeOp = 0;
			if (!e.sets)
				e.freePlane = 0;
			return e;
		}

		/** @brief Our program against the engine's: the counts, the first differing token, the first differing set, then SAME or DIFFERS. */
		std::string DumpCompare(const PortalModel::Program& a_ours, const DumpEngineProgram& a_engine)
		{
			std::string out = fmt::format("the engine's {} ops {} sets{}", a_engine.freeOp, a_engine.freePlane, a_engine.skipView ? ", skipView" : "");
			bool same = a_ours.freeOp == a_engine.freeOp && a_ours.freePlane == a_engine.freePlane;
			if (!same)
				out += "; the counts differ";
			const std::uint32_t ops = std::min<std::uint32_t>({ a_ours.freeOp, a_engine.freeOp, static_cast<std::uint32_t>(a_ours.ops.size()) });
			for (std::uint32_t i = 0; i < ops; ++i)
				if (a_ours.ops[i].word != a_engine.ops[i].word) {
					out += fmt::format("; the streams differ at token {} (ours {}, the engine's {})", i, a_ours.ops[i].word, a_engine.ops[i].word);
					same = false;
					break;
				}
			const std::uint32_t sets = std::min<std::uint32_t>({ a_ours.freePlane, a_engine.freePlane, static_cast<std::uint32_t>(a_ours.sets.size()) });
			for (std::uint32_t s = 0; s < sets; ++s)
				if (!DumpSetsAgree(a_ours.sets[s], a_engine.sets[s])) {
					out += fmt::format("; set {} differs (mask {:#x}, the engine's {:#x})", s, a_ours.sets[s].mask, a_engine.sets[s].mask);
					same = false;
					break;
				}
			if (a_ours.skipView != a_engine.skipView) {
				out += "; skipView differs";
				same = false;
			}
			return out + (same ? " <- SAME" : " <- DIFFERS");
		}
	}

	bool PortalViews::DumpWanted(std::uint32_t a_roomCount)
	{
		static const bool enabled = RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP") == "1";
		if (!enabled || a_roomCount == 0 || dump.builds++ % kDumpPeriod != 0)
			return false;
		dump.lines.clear();
		dump.walks = 0;
		dump.startRooms.clear();
		dump.startStates.clear();
		return true;
	}

	std::string PortalViews::RoomLabel(const void* a_room) const
	{
		if (!a_room)
			return "unbound";
		if (roomIndex)
			if (const auto it = roomIndex->find(a_room); it != roomIndex->end())
				return fmt::format("room {}", it->second);
		return fmt::format("room {} (not in the graph's list)", a_room);
	}

	void PortalViews::DumpHeader(const RE::NiPoint3& a_nearPoint, float a_near, float a_pad)
	{
		const auto* cam = camera.camera;
		const auto forward = [&](std::uint32_t a_row) { return At<float>(cam, kCameraRotation + 4 * (3 * a_row)); };
		const void* graph = frame.graph;
		Note(
			"graph {}: {} rooms, {} graph portals, {} graph occluders; eye ({:.1f} {:.1f} {:.1f}), forward ({:.3f} {:.3f} {:.3f}), near {:.2f}, near point "
			"({:.1f} {:.1f} {:.1f}); view mask {:#x}, pad {:.1f}; engine walk {}",
			graph, roomList.size(), ListCount(graph, kGraphPortals), ListCount(graph, kGraphOccluders), camera.eye.x, camera.eye.y, camera.eye.z, forward(0), forward(1),
			forward(2), a_near, a_nearPoint.x, a_nearPoint.y, a_nearPoint.z, camera.view.mask, a_pad, Features::Portals::EngineWalkKept() ? "kept" : "skipped");
	}

	void PortalViews::DumpFinish()
	{
		const void* graph = frame.graph;
		const bool engineKept = Features::Portals::EngineWalkKept();
		const auto* entry = engineKept ? DumpEngineEntry() : nullptr;

		// The occluders of the graph and of every room, once each, with the lists that hold them.
		{
			std::vector<const void*> order;
			ankerl::unordered_dense::map<const void*, std::string> owners;
			const auto add = [&](const void* a_occluder, const std::string& a_owner) {
				if (!a_occluder)
					return;
				auto [it, added] = owners.try_emplace(a_occluder, a_owner);
				if (added)
					order.push_back(a_occluder);
				else
					it->second += ", " + a_owner;
			};
			ForList(graph, kGraphOccluders, [&](const void* a_occluder) { add(a_occluder, "graph"); });
			for (const void* room : roomList)
				if (room)
					ForList(room, kRoomOccluders, [&](const void* a_occluder) { add(a_occluder, RoomLabel(room)); });
			for (const void* occluder : order) {
				const bool plane = IsPlane(occluder);
				const auto start = dump.startStates.find(occluder);
				const auto end = states.find(occluder);
				const auto f = edgeFlags.find(occluder);
				const auto* g = reinterpret_cast<const std::uint8_t*>(occluder) + kDumpShapeFlags;
				std::string flags = "-";
				if (f != edgeFlags.end())
					flags = fmt::format("{}{}{}{}", f->second[0], f->second[1], f->second[2], f->second[3]);
				// A box's bound shape caches a cull result at +0x10 (0 stale, 1 in, 2 out), which the engine's culls write.
				if (const void* bound = plane ? nullptr : At<const void*>(occluder, kBoxBound))
					flags += fmt::format(", bound shape {} cache {}", bound, At<std::uint32_t>(bound, 0x10));
				Note("occluder {} {} of {}: at ({:.0f} {:.0f} {:.0f}) half {:.0f}x{:.0f}{}; DCLF's state {} -> {}, flags {}; the engine's state {}, flags {}{}{}{}",
					occluder, plane ? "plane" : "box", owners[occluder], At<float>(occluder, kShapeCentre), At<float>(occluder, kShapeCentre + 4),
					At<float>(occluder, kShapeCentre + 8), At<float>(occluder, kShapeHalfX), At<float>(occluder, kShapeHalfY),
					plane && At<std::uint8_t>(occluder, kPlaneTwoSided) ? ", two-sided" : "", start == dump.startStates.end() ? 0u : start->second,
					end == states.end() ? 0u : end->second, flags, At<std::uint32_t>(occluder, kDumpShapeState), g[0], g[1], g[2], g[3]);
			}
		}

		// Every program DCLF built, against the engine's frustum for the same key.
		struct EngineSlot
		{
			const void* key;
			const std::byte* value;
		};
		std::vector<EngineSlot> engineSlots;
		if (entry) {
			const std::uint32_t capacity = At<std::uint32_t>(entry, kDumpEntryMapCapacity);
			const auto* slots = At<const std::byte*>(entry, kDumpEntryMapEntries);
			for (std::uint32_t i = 0; slots && i < capacity && i < (1u << 20); ++i) {
				const auto* slot = slots + std::size_t(i) * 0x18;
				if (At<const void*>(slot, 0x10))
					engineSlots.push_back({ At<const void*>(slot, 0), At<const std::byte*>(slot, 8) });
			}
		}
		const auto engineFor = [&](const void* a_key, std::uint32_t& a_count) {
			const std::byte* first = nullptr;
			a_count = 0;
			for (const auto& slot : engineSlots)
				if (slot.key == a_key) {
					if (!a_count++)
						first = slot.value;
				}
			return first;
		};
		const auto programNumber = [&](const void* a_room) -> std::int64_t {
			if (roomIndex)
				if (const auto it = roomIndex->find(a_room); it != roomIndex->end())
					return 1 + static_cast<std::int64_t>(it->second);
			return -1;
		};
		for (std::size_t i = 0; i < frame.roomKeys.size(); ++i) {
			const void* room = frame.roomKeys[i];
			const auto& p = frame.rooms[i];
			std::string engine = "the engine walk is skipped: no comparison";
			if (entry) {
				std::uint32_t count = 0;
				const auto* value = engineFor(room, count);
				engine = !count ? "not in the engine's map <- DIFFERS" :
				         !value ? "in the engine's map with no frustum" :
				                  DumpCompare(p, DumpReadEngine(value)) + (count > 1 ? fmt::format(" ({} entries under the key)", count) : std::string());
			}
			Note("program {} = {}: {} ops {} sets{}{}; {}", programNumber(room), RoomLabel(room), p.freeOp, p.freePlane, p.skipView ? ", skipView" : "",
				p.finalized ? "" : ", not finalized", engine);
		}
		Note("program 0 = unbound: {} ops {} sets{}, reached {}; {}", frame.unbound.freeOp, frame.unbound.freePlane, frame.unbound.skipView ? ", skipView" : "",
			frame.visibleUnbound, entry ? DumpCompare(frame.unbound, DumpReadEngine(entry + kDumpEntryUnbound)) + fmt::format(", reached {}", At<std::uint8_t>(entry, kDumpEntryVisibleUnbound) != 0) : std::string("no comparison"));
		if (entry) {
			for (const auto& slot : engineSlots)
				if (programNumber(slot.key) > 0 && FindRoom(slot.key) < 0)
					Note("{}: in the engine's map, not reached by DCLF <- DIFFERS", RoomLabel(slot.key));
			const auto* accum = At<const void* const*>(entry, kDumpEntryAccum);
			const std::uint32_t accumSize = accum ? At<std::uint32_t>(entry, kDumpEntryAccumSize) : 0;
			const bool sameAccum = accumSize == frame.accumulated.size() && (accumSize == 0 || std::equal(frame.accumulated.begin(), frame.accumulated.end(), accum));
			Note("popped rooms: DCLF {}, the engine {}{}; camera room: DCLF {}, the engine {}", frame.accumulated.size(), accumSize, sameAccum ? " (same order)" : " <- DIFFERS",
				frame.cameraRoom ? RoomLabel(frame.cameraRoom) : std::string("none"),
				At<const void*>(entry, kDumpEntryCameraRoom) ? RoomLabel(At<const void*>(entry, kDumpEntryCameraRoom)) : std::string("none"));
		}

		// Program 1 and each start room: the stream, the records the GPU and the CPU run ("op N" in a verdict is a record), the sets.
		std::vector<const void*> decode;
		if (!roomList.empty() && roomList[0])
			decode.push_back(roomList[0]);
		for (const void* room : dump.startRooms)
			if (std::find(decode.begin(), decode.end(), room) == decode.end())
				decode.push_back(room);
		for (const void* room : decode) {
			const auto number = programNumber(room);
			const auto found = FindRoom(room);
			if (found < 0) {
				Note("program {} ({}): not reached", number, RoomLabel(room));
				continue;
			}
			const auto& p = frame.rooms[found];
			Note("program {} stream: {}", number, DumpTokens(p.ops.data(), std::min<std::uint32_t>(p.freeOp, static_cast<std::uint32_t>(p.ops.size()))));
			if (p.freeOp && p.finalized) {
				try {
					const auto compiled = PortalBytecode::Lower<DumpOp>(std::span(p.ops).first(std::min<std::size_t>(p.freeOp + 3, p.ops.size())), p.firstOp, p.freePlane);
					for (std::size_t i = 0; i < compiled.instructions.size(); ++i) {
						const auto& op = compiled.instructions[i];
						if (op.kind == PortalBytecode::kAccept || op.kind == PortalBytecode::kReject)
							Note("program {} op {}: {}", number, i, op.kind == PortalBytecode::kAccept ? "ACCEPT" : "REJECT");
						else
							Note("program {} op {}: {} test, set {} -> {} if it passes, else {}", number, i, op.kind == PortalBytecode::kPortal ? "portal" : "occluder", op.set,
								op.yes, op.no);
					}
				} catch (const std::exception& e) {
					Note("program {}: not lowered ({})", number, e.what());
				}
			}
			for (std::uint32_t s = 0; s < p.freePlane && s < p.sets.size(); ++s)
				Note("program {} set {}: {}", number, s, DumpSetText(p.sets[s]));
			if (entry) {
				std::uint32_t count = 0;
				if (const auto* value = engineFor(room, count)) {
					const auto e = DumpReadEngine(value);
					Note("program {} the engine's stream: {}", number, DumpTokens(e.ops, e.freeOp));
					for (std::uint32_t s = 0; s < e.freePlane; ++s)
						if (s >= p.freePlane || s >= p.sets.size() || !DumpSetsAgree(p.sets[s], e.sets[s]))
							Note("program {} the engine's set {}: {}", number, s, DumpSetText(e.sets[s]));
				}
			}
		}

		for (const auto& line : dump.lines)
			logger::info("[DCLF] portal dump {}: {}", frame.sceneFrame, line);
		dump.lines.clear();
	}
}
