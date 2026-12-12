// The portal dump: the main camera's walk written out, with the engine's own walk beside it. Render thread, in Build.
// CS_DCLF_PORTAL_DUMP takes one every 300 walks and logs it, every line starting "[DCLF] portal dump <frame>:". A
// diagnostic capture takes one in its window and keeps the same lines for portals.txt (PortalCapture.h).
// The walk's lines come first, in the order the walk ran. Then the occluders, every program against the engine's visibility
// map, and the stream, records and plane sets of every reached program.
// The engine's map and the shapes' engine state are this update's only while the engine's walk runs (guest, d3d11).
// Then the engine's scene list entries by the room above each. The first full judge after the dump writes a sample of the roots
// ("root ..."): each root's program and why, its chain to the top, and how the engine's list culls would reach it. With
// CS_DCLF_PORTAL_DUMP=2, and always for a capture, it also writes one line per root ("every root: ...").
// The chains come from the scene family's records (ScenePublish::GateFactsOf), as the judge's do: the judge runs on native's render
// thread beside the game thread's next update, which can free any node above a root. A chain node is named by its address and gate
// kind; only the root and a scene list entry, which are held, are read themselves. The cull replay tests the root's hidden bit only.

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CullInputs.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <mutex>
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

		/** @brief A node's part in the engine's room culls (BSMultiBoundRoom/BSPortalSharedNode/BSMultiBoundNode::OnVisible). */
		enum class DumpKind : std::uint8_t
		{
			kRoom,
			kShared,
			kMultiBound,  // a BSMultiBoundNode, or a class derived from it other than a room
			kOther,
		};
		DumpKind DumpKindOf(const RE::NiAVObject* a_node)
		{
			static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
			static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
			if (Engine::VtableIs(a_node, room))
				return DumpKind::kRoom;
			if (Engine::VtableIs(a_node, shared))
				return DumpKind::kShared;
			for (const auto* rtti = a_node->GetRTTI(); rtti; rtti = rtti->GetBaseRTTI())
				if (rtti->GetName() && std::string_view(rtti->GetName()) == "BSMultiBoundNode")
					return DumpKind::kMultiBound;
			return DumpKind::kOther;
		}

		/** @brief A BSMultiBoundNode's (or room's) cullingMode, the process mode its OnVisible gives its children. */
		std::uint32_t DumpCullMode(const RE::NiAVObject* a_node)
		{
			return static_cast<std::uint32_t>(static_cast<const RE::BSMultiBoundNode*>(a_node)->GetRuntimeData().cullingMode);  // lifetime-ok: a root or scene list entry, both held
		}

		const char* DumpModeName(std::uint32_t a_mode)
		{
			static constexpr const char* kNames[] = { "normal", "all pass", "all fail", "ignore multibounds", "force multibounds" };
			return a_mode < std::size(kNames) ? kNames[a_mode] : "?";
		}

		/** @brief "BSFadeNode 0x... 'name' flags 0x...", with a multibound's cull mode and its kind. */
		std::string DumpNodeText(const RE::NiAVObject* a_node, DumpKind a_kind)
		{
			const auto* rtti = a_node->GetRTTI();
			const char* name = a_node->name.c_str();
			std::string out = fmt::format("{} {} '{}' flags {:#x}", rtti && rtti->GetName() ? rtti->GetName() : "?", fmt::ptr(a_node), name ? name : "",
				Engine::FlagsOf(a_node));
			if (a_kind == DumpKind::kRoom || a_kind == DumpKind::kMultiBound) {
				const std::uint32_t mode = DumpCullMode(a_node);
				out += fmt::format(" cull mode {} ({})", mode, DumpModeName(mode));
			}
			if (a_kind == DumpKind::kShared)
				out += " (portal shared node)";
			return out;
		}

		/** @brief A node's chain and gates, itself first, from the records the judge reads. An empty chain: no record, which the judge has counted already. */
		ScenePublish::GateFacts DumpFacts(const void* a_node)
		{
			ScenePublish::GateFacts facts;
			if (ScenePublish::Publishing())
				ScenePublish::GateFactsOf(a_node, facts);
			else
				Portals::GateFactsOf(a_node, facts);
			return facts;
		}

		/** @brief The gate record of a chain node, or null for a node the portal culls pass through. */
		const ScenePublish::GateNode* DumpGate(const ScenePublish::GateFacts& a_facts, const void* a_node)
		{
			const auto it = std::ranges::find(a_facts.gates, a_node, &ScenePublish::GateNode::node);
			return it != a_facts.gates.end() ? &*it : nullptr;
		}

		DumpKind DumpKindOf(const ScenePublish::GateNode* a_gate)
		{
			using Kind = ScenePublish::GateNode::Kind;
			return !a_gate ? DumpKind::kOther : a_gate->kind == Kind::Room ? DumpKind::kRoom :
			                                a_gate->kind == Kind::Shared   ? DumpKind::kShared :
			                                                                 DumpKind::kMultiBound;
		}

		/** @brief A chain node from its record: "0x... room cull mode 0 (normal)", "0x... portal shared node", "0x... multibound ...". */
		std::string DumpLinkText(const void* a_node, const ScenePublish::GateNode* a_gate)
		{
			std::string out = fmt::format("{}", a_node);
			switch (DumpKindOf(a_gate)) {
			case DumpKind::kRoom:
				out += fmt::format(" room, cull mode {} ({})", a_gate->cullingMode, DumpModeName(a_gate->cullingMode));
				break;
			case DumpKind::kShared:
				out += " portal shared node";
				break;
			case DumpKind::kMultiBound:
				out += fmt::format(" multibound, cull mode {} ({}){}", a_gate->cullingMode, DumpModeName(a_gate->cullingMode), a_gate->shape ? ", shape" : "");
				break;
			case DumpKind::kOther:
				break;
			}
			return out;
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

	bool PortalViews::DumpWanted()
	{
		static const auto value = RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP");
		static const bool enabled = value == "1" || value == "2";
		dump.log = enabled && dump.builds++ % kDumpPeriod == 0;
		dump.capture = Features::Portals::CaptureDump::ClaimWalk(dump.captureId);
		if (!dump.log && !dump.capture)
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

	void PortalViews::DumpHeader(const RE::NiPoint3& a_nearPoint, float a_near)
	{
		const auto* cam = camera.camera;
		const auto forward = [&](std::uint32_t a_row) { return At<float>(cam, kCameraRotation + 4 * (3 * a_row)); };
		const void* graph = frame.graph;
		Note(
			"graph {}: {} rooms, {} graph portals, {} graph occluders; eye ({:.1f} {:.1f} {:.1f}), forward ({:.3f} {:.3f} {:.3f}), near {:.2f}, near point "
			"({:.1f} {:.1f} {:.1f}); view mask {:#x}; engine walk {}. This is the engine walk (the game camera's view); the render programs come from a "
			"walk at the same eye with no view test",
			graph, roomList.size(), ListCount(graph, kGraphPortals), ListCount(graph, kGraphOccluders), camera.eye.x, camera.eye.y, camera.eye.z, forward(0), forward(1),
			forward(2), a_near, a_nearPoint.x, a_nearPoint.y, a_nearPoint.z, camera.view.mask, Features::Portals::EngineWalkKept() ? "kept" : "skipped");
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
		// The shared nodes' frustums. The engine builds them in Main::Draw, after this walk, so there is no comparison.
		for (std::size_t k = 0; k < sharedNodes.size() && k < frame.shared.size(); ++k) {
			const auto& shared = sharedNodes[k];
			const auto& p = frame.shared[k];
			const auto number = 1 + roomList.size() + k;
			if (!frame.sharedReached[k]) {
				Note("program {} = shared node {} ({} and {}): not culled into", number, shared.node, RoomLabel(shared.rooms[0]), RoomLabel(shared.rooms[1]));
				continue;
			}
			Note("program {} = shared node {} ({} and {}): {} ops {} sets{}; stream: {}", number, shared.node, RoomLabel(shared.rooms[0]), RoomLabel(shared.rooms[1]),
				p.freeOp, p.freePlane, p.finalized ? "" : " (the view test alone)", DumpTokens(p.ops.data(), std::min<std::uint32_t>(p.freeOp, static_cast<std::uint32_t>(p.ops.size()))));
		}
		Note("program {} = the always-render children: {}", 1 + roomList.size() + sharedNodes.size(),
			frame.accumulated.empty() ? "unbound space's (no popped room)" : "the view test alone");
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

		// Every room, program 1 and the start rooms first: the stream, the records the GPU and the CPU run ("op N" in a verdict is a record), the sets.
		std::vector<const void*> decode;
		if (!roomList.empty() && roomList[0])
			decode.push_back(roomList[0]);
		for (const void* room : dump.startRooms)
			if (std::find(decode.begin(), decode.end(), room) == decode.end())
				decode.push_back(room);
		for (const void* room : roomList)
			if (room && std::find(decode.begin(), decode.end(), room) == decode.end())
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

		// The scene lists, then the roots at the next full judge: a new structure count makes the judge rejudge every root.
		auto input = std::make_shared<RootDumpInput>();
		input->frame = frame.sceneFrame;
		input->log = dump.log;
		input->capture = dump.capture;
		input->captureId = dump.captureId;
		DumpSceneLists(*input);
		{
			std::scoped_lock lock(rootDumpLock);
			// A dump whose roots no judge has written yet hands its destinations to this one's.
			if (rootDumpInput) {
				input->log = input->log || rootDumpInput->log;
				if (rootDumpInput->capture && !input->capture) {
					input->capture = true;
					input->captureId = rootDumpInput->captureId;
				}
			}
			rootDumpInput = std::move(input);
		}
		dumps.fetch_add(1, std::memory_order_relaxed);

		if (dump.log)
			for (const auto& line : dump.lines)
				logger::info("[DCLF] portal dump {}: {}", frame.sceneFrame, line);
		if (dump.capture)
			Features::Portals::CaptureDump::PutWalk(dump.captureId, frame.sceneFrame, std::move(dump.lines));
		dump.lines.clear();
	}

	void PortalViews::DumpSceneLists(RootDumpInput& a_input)
	{
		// The lists hold NiPointers, so each entry is alive. In guest they are the last Main::Draw's, less the roots DCLF's filter took
		// out; native builds none.
		using SceneList = RE::BSTArray<RE::NiPointer<RE::NiAVObject>>;
		const auto* lists = Engine::Global<SceneList*>(Engine::Address::kSceneLists);
		const std::uint32_t count = lists ? Engine::Global<std::uint32_t>(Engine::Address::kSceneListCount) : 0;
		const auto& extra = Engine::Global<SceneList>(Engine::Address::kExtraList);
		a_input.listsRead = lists != nullptr;
		std::map<std::string, std::uint32_t> byRoom;
		std::vector<std::string> notes;
		std::uint32_t entries = 0, omitted = 0;
		const auto visit = [&](const RE::NiAVObject* a_entry, std::string_view a_list) {
			if (!a_entry)
				return;
			++entries;
			a_input.listEntries.insert(a_entry);
			// The room above the entry, as ProgramOf finds it (the entry itself included).
			const void* room = nullptr;
			std::uint32_t depth = 0;
			const auto entryChain = DumpFacts(a_entry).chain;
			for (const void* node : entryChain) {
				if (roomIndex && roomIndex->contains(node)) {
					room = node;
					break;
				}
				++depth;
			}
			const std::string label = room ? RoomLabel(room) + (FindRoom(room) < 0 ? " (not reached)" : "") : std::string("no room");
			++byRoom[label];
			const DumpKind kind = DumpKindOf(a_entry);
			// Structure entries, and entries under a room the walk did not reach: the engine culls those without that room's test.
			if (kind == DumpKind::kOther && (!room || FindRoom(room) >= 0))
				return;
			if (notes.size() >= 40) {
				++omitted;
				return;
			}
			notes.push_back(fmt::format("{} entry {}, under {}{}", a_list, DumpNodeText(a_entry, kind), label, room && depth ? fmt::format(" at depth {}", depth) : std::string()));
		};
		for (std::uint32_t l = 0; l < count && l < 64; ++l)
			for (const auto& entry : lists[l])
				visit(entry.get(), fmt::format("list {}", l));
		for (const auto& entry : extra)
			visit(entry.get(), "extra list");
		std::string rooms;
		for (const auto& [label, n] : byRoom)
			rooms += fmt::format("{}{} {}", rooms.empty() ? "" : ", ", label, n);
		Note("scene lists: {} lists, {} entries{}; by the room above: {}", count, entries, lists ? "" : " (no lists)", rooms.empty() ? std::string("none") : rooms);
		for (const auto& note : notes)
			Note("scene lists: {}", note);
		if (omitted)
			Note("scene lists: {} more structure or unreached-room entries not listed", omitted);
	}

	void PortalViews::DumpJudgedRoots(const Api::RootProgramsJudge& a_roots)
	{
		static const auto value = RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP");
		// Only a full judge (every root slot asked about) sees every root. It takes the input only a dump leaves.
		if (a_roots.roots.size() != a_roots.nodes.size() || a_roots.Count() == 0)
			return;
		std::shared_ptr<const RootDumpInput> input;
		{
			std::scoped_lock lock(rootDumpLock);
			input = std::move(rootDumpInput);
		}
		if (!input)
			return;
		const auto* context = FrameContext();
		const auto words = FramePrograms();
		const auto* rooms = context ? context->rooms.get() : nullptr;
		const auto word = [&](std::size_t a_index) { return a_index < words.size() ? words[a_index] : 0u; };
		const std::uint32_t programCount = word(kPortalSetBytes / 4);
		const auto entryWord = [&](std::uint32_t a_program, std::uint32_t a_word) {
			return word(kPortalHeaderBytes / 4 + std::size_t(a_program) * (kPortalDirectoryBytes / 4) + a_word);
		};
		const auto reached = [&](std::uint32_t a_program) { return a_program < programCount && (a_program == 0 || (entryWord(a_program, 0) & kPortalReached)); };
		const auto roomOf = [&](const void* a_node) -> std::int64_t {
			if (rooms)
				if (const auto it = rooms->find(a_node); it != rooms->end())
					return it->second;
			return -1;
		};
		// A portal shared node's program, else -1.
		const auto* contextShared = context ? context->sharedPrograms.get() : nullptr;
		const auto sharedOf = [&](const void* a_node) -> std::int64_t {
			if (contextShared)
				if (const auto it = contextShared->find(a_node); it != contextShared->end())
					return it->second;
			return -1;
		};
		// Whether the chain ends (no parent, not cut) at an always-render child, as ProgramOf finds it.
		const auto alwaysRenderTop = [&](const std::vector<const void*>& a_chain) {
			return context && context->alwaysRender && !a_chain.empty() && context->alwaysRender->contains(a_chain.back());
		};
		// The log's every-root lines follow the switch. The capture's always has them.
		const bool logEvery = input->log && value == "2";
		const bool everyRoot = logEvery || input->capture;
		VisibleSetHold visible;
		// A portal shared node's two rooms, from the walk's graph keys.
		const auto sidesOf = [&](const void* a_shared) -> std::string {
			if (!visible || !visible->graph)
				return "rooms unknown";
			const auto it = visible->graph->shared.find(a_shared);
			if (it == visible->graph->shared.end())
				return "rooms unknown";
			const auto side = [&](const void* a_room) { return a_room ? fmt::format("room {}", roomOf(a_room)) : std::string("unbound"); };
			return fmt::format("{} and {}", side(it->second[0]), side(it->second[1]));
		};
		std::vector<std::string> lines, every;
		std::vector<Features::Portals::History::RootRecord> records;
		std::map<std::uint32_t, std::uint32_t> totals, logged;  // roots per program, and logged per program
		std::uint32_t unreachedLogged = 0, unreachedRoots = 0;
		for (std::size_t i = 0, n = a_roots.Count(); i < n; ++i) {
			const auto* root = static_cast<const RE::NiAVObject*>(a_roots.Root(i));  // lifetime-ok: a root Core lists, as the judge reads it
			const std::uint32_t program = a_roots.programs[a_roots.asked[i]];
			const bool unreached = program != kPortalNoProgram && !reached(program);
			unreachedRoots += unreached ? 1 : 0;
			++totals[program];
			auto& seen = logged[program];
			if (everyRoot) {
				// One short line per root, so two runs can be compared root by root.
				float listed[4]{};
				if (const auto table = ScenePublish::NewestTable())
					(void)table->BoundOf(root, listed);
				std::int64_t room = -1;
				const void* shared = nullptr;
				const auto rootChain = DumpFacts(root).chain;
				for (const void* node : rootChain) {
					if ((room = roomOf(node)) >= 0)
						break;
					if (sharedOf(node) >= 0) {
						shared = node;
						break;
					}
				}
				const std::string under = rootChain.empty()                      ? std::string(", no chain record") :
				                          shared                                 ? fmt::format(", shared node {}", shared) :
				                          room < 0 && alwaysRenderTop(rootChain) ? std::string(", always-render") :
				                                                                   std::string();
				every.push_back(fmt::format("every root: '{}' ({:.0f} {:.0f} {:.0f}) r {:.0f}: room {}{}, program {}", root->name.c_str(), listed[0], listed[1], listed[2],
					listed[3], room, under, program == kPortalNoProgram ? std::string("none") : std::to_string(program)));
				// The capture's portal history tests each root against every frame's programs and drawn camera (roots.txt).
				if (input->capture)
					records.push_back({ reinterpret_cast<std::uintptr_t>(root), root->name.c_str() ? root->name.c_str() : "", { listed[0], listed[1], listed[2], listed[3] },
						program, Engine::FlagsOf(root), room, under });
			}
			if (unreached ? unreachedLogged >= 20 : seen >= 3)
				continue;
			++seen;
			unreachedLogged += unreached ? 1 : 0;

			// The root: owner, bound record, program and why.
			ScenePublish::ChainFacts facts;
			const auto factsState = ScenePublish::ChainFactsOf(root, facts);
			float bound[4]{};
			const auto table = ScenePublish::NewestTable();
			const auto boundState = table ? table->BoundOf(root, bound) : ScenePublish::ChainState::Unknown;
			const auto gates = DumpFacts(root);
			const auto& chain = gates.chain;
			std::size_t roomDepth = chain.size();
			for (std::size_t d = 0; d < chain.size(); ++d)
				if (roomOf(chain[d]) >= 0 || sharedOf(chain[d]) >= 0) {
					roomDepth = d;
					break;
				}
			std::string why;
			if (program == kPortalNoProgram)
				why = chain.empty() ? "no chain record" : "no rooms index";
			else if (roomDepth < chain.size() && roomOf(chain[roomDepth]) < 0) {
				// A portal shared node: its frustum is the OR of its portal's rooms' programs, culled into once a popped room has the portal.
				why = fmt::format("nearest portal shared node {} at depth {} ({}), {}{}", chain[roomDepth], roomDepth, sidesOf(chain[roomDepth]),
					reached(program) ? "culled into" : "NOT culled into (no popped room has its portal)",
					reached(program) ? fmt::format(", {} ops", entryWord(program, 1)) : std::string());
			} else if (roomDepth < chain.size())
				why = fmt::format("nearest room ancestor room {} at depth {}, cull mode {}, {}", roomOf(chain[roomDepth]), roomDepth, entryWord(program, 6),
					reached(program) ? "reached" : "NOT reached");
			else if (alwaysRenderTop(chain))
				why = fmt::format("an always-render child of the portal graph with no parent, culled after the rooms ({} ops)", entryWord(program, 1));
			else
				why = "no room ancestor (unbound space)";
			lines.push_back(fmt::format("root {} of {} {:08X} ({}): bound ({:.0f} {:.0f} {:.0f}) r {:.0f}{}; program {}: {}{}", DumpNodeText(root, DumpKindOf(root)),
				facts.ownerType == RE::FormType::None ? std::string("no owner") : fmt::format("type {}", static_cast<std::uint32_t>(facts.ownerType)), facts.ownerID,
				factsState == ScenePublish::ChainState::Known ? "known" : factsState == ScenePublish::ChainState::OutOfWorld ? "out of world" :
																															   "no record",
				bound[0],
				bound[1], bound[2], bound[3], boundState == ScenePublish::ChainState::Known ? "" : " (no bound record)", program == kPortalNoProgram ? std::string("none") : std::to_string(program),
				why, unreached ? " <- UNREACHED" : ""));

			// The chain, the root first.
			std::string text;
			for (std::size_t d = 1; d < chain.size(); ++d) {
				text += fmt::format("{}[{}] {}{}{}", text.empty() ? "" : "; ", d, DumpLinkText(chain[d], DumpGate(gates, chain[d])),
					roomOf(chain[d]) >= 0 ? fmt::format(" = room {}", roomOf(chain[d])) : std::string(),
					input->listEntries.contains(chain[d]) ? " <- list entry" : "");
			}
			lines.push_back(fmt::format("  chain{}: {}", input->listEntries.contains(root) ? " (the root is a list entry)" : "",
				chain.empty() ? std::string("no record") : text.empty() ? std::string("no parent") :
																		  text));

			// How the engine's list cull reaches the root from each list entry on its chain (outermost first), or from the top with none.
			// BSMultiBoundRoom::OnVisible skips a room with no frustum outside modes 1 and 3; a room whose own mode is not 1 or 3 installs
			// its frustum (none when not reached) and gives its mode outside modes 3 and 4; BSPortalSharedNode alike with its own
			// frustum; a kAllPass BSMultiBoundNode culls its children in mode 1 outside mode 3; a hidden node culls its subtree.
			std::vector<std::size_t> starts;
			for (std::size_t d = chain.size(); d-- > 0;)
				if (input->listEntries.contains(chain[d]))
					starts.push_back(d);
			const bool fromTop = starts.empty();
			if (fromTop && !chain.empty())
				starts.push_back(chain.size() - 1);
			for (const std::size_t start : starts) {
				std::uint32_t mode = 0;
				std::string frustum = "unbound space's (the list process's)";
				std::string verdict;
				for (std::size_t d = start + 1; d-- > 0 && verdict.empty();) {
					const void* node = chain[d];
					const auto* gate = DumpGate(gates, node);
					// The root is held. The records keep no hidden bit for the nodes above it.
					if (d == 0 && Engine::IsHidden(root)) {
						verdict = fmt::format("culled: [{}] hidden", d);
						break;
					}
					switch (DumpKindOf(gate)) {
					case DumpKind::kRoom:
						{
							const auto index = roomOf(node);
							const bool in = index >= 0 && reached(static_cast<std::uint32_t>(index + 1));
							if (!in && mode != 1 && mode != 3) {
								verdict = fmt::format("skipped: [{}] room {} not in the map, mode {}", d, index, mode);
								break;
							}
							const std::uint32_t roomMode = gate->cullingMode;
							if (roomMode != 1 && roomMode != 3)
								frustum = in ? fmt::format("room {}'s (program {})", index, index + 1) : fmt::format("none (room {} not in the map)", index);
							if (mode != 3 && mode != 4)
								mode = roomMode;
							break;
						}
					case DumpKind::kShared:
						{
							const bool in = !visible || visible->Visible(node).visible;
							if (!in && mode != 1 && mode != 3) {
								verdict = fmt::format("skipped: [{}] shared node not in the map, mode {}", d, mode);
								break;
							}
							const auto sharedProgram = sharedOf(node);
							frustum = fmt::format("shared node [{}]'s ({}{})", d, visible ? (in ? "in the map" : "not in the map") : "no visible set",
								sharedProgram >= 0 ? fmt::format(", program {}", sharedProgram) : std::string());
							break;
						}
					case DumpKind::kMultiBound:
						if (gate->cullingMode == 1 && mode != 3)
							mode = 1;
						break;
					case DumpKind::kOther:
						break;
					}
				}
				if (verdict.empty())
					verdict = mode == 1 ? std::string("drawn untested (mode 1)") :
					          mode == 2 ? std::string("culled (mode 2)") :
					                      fmt::format("tested in mode {} against {}", mode, frustum);
				lines.push_back(fmt::format("  the engine's cull from {}: {}", fromTop ? fmt::format("the top [{}] (no list entry on the chain)", start) : fmt::format("list entry [{}]", start),
					verdict));
			}
		}
		std::string counts;
		for (const auto& [program, n] : totals)
			counts += fmt::format("{}{} {}{}", counts.empty() ? "" : ", ", program == kPortalNoProgram ? std::string("none") : std::to_string(program), n,
				program != kPortalNoProgram && !reached(program) ? " (not reached)" : "");
		auto summary = fmt::format("roots at the judge (context frame {}): {} roots, {} under an unreached room or shared node; roots by program: {}; lists {}",
			context ? context->frame : ~0u, a_roots.Count(), unreachedRoots, counts.empty() ? std::string("none") : counts, input->listsRead ? "read" : "absent");
		// The summary, then every root, then the sample.
		if (input->log) {
			logger::info("[DCLF] portal dump {}: {}", input->frame, summary);
			if (logEvery)
				for (const auto& line : every)
					logger::info("[DCLF] portal dump {}: {}", input->frame, line);
			for (const auto& line : lines)
				logger::info("[DCLF] portal dump {}: {}", input->frame, line);
		}
		if (input->capture) {
			if (context)
				Features::Portals::History::NoteRoots(std::move(records), context->rooms.get(), context->sharedPrograms.get(), context->generation);
			std::vector<std::string> captured;
			captured.reserve(1 + every.size() + lines.size());
			captured.push_back(std::move(summary));
			std::ranges::move(every, std::back_inserter(captured));
			std::ranges::move(lines, std::back_inserter(captured));
			Features::Portals::CaptureDump::PutRoots(input->captureId, std::move(captured));
		}
	}
}
