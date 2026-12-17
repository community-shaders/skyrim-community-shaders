// Portal and occluder programs for the main camera and the shadow lights, built on the render thread.
// Each function names the engine function it ports (AE 1.6.1170). The arithmetic keeps the engine's grouping wherever it decides
// a comparison, so results match bit for bit.

#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/RoomVisibility.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/FrameCamera.h"

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include <Tracy/Tracy.hpp>
#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <numbers>

namespace DCLF
{
	namespace
	{
		using namespace Engine;
		using namespace PortalShapes;

		/** @brief The ceiling as the box silhouette takes it: cvttss2si, then up by one unless exact or negative (INT_MIN saturates). */
		std::int32_t Ceil(float a_value)
		{
			std::int32_t t = std::isfinite(a_value) && std::abs(a_value) < 2147483520.0f ? static_cast<std::int32_t>(a_value) : std::numeric_limits<std::int32_t>::min();
			if (t != std::numeric_limits<std::int32_t>::min() && static_cast<float>(t) != a_value)
				t += std::signbit(a_value) ? 0 : 1;
			return t;
		}

		/** @brief FUN_140e19490 / FUN_140e1a030: a quickhull of eight integer points, evaluated in float. */
		struct Hull
		{
			struct Node
			{
				std::uint32_t index = 0, next = 0;
			};
			std::array<Node, 16> nodes{};
			std::uint32_t used = 0;
			const std::array<std::array<std::int32_t, 2>, 8>* points = nullptr;

			struct Line
			{
				float a, b, c;
				float Side(const std::array<std::int32_t, 2>& p) const { return (static_cast<float>(p[0]) * a + static_cast<float>(p[1]) * b) - c; }
			};
			Line Through(const std::array<std::int32_t, 2>& a_from, const std::array<std::int32_t, 2>& a_to) const
			{
				const float a = static_cast<float>(a_from[1]) - static_cast<float>(a_to[1]);
				const float b = static_cast<float>(a_to[0]) - static_cast<float>(a_from[0]);
				return { a, b, static_cast<float>(a_from[0]) * a + b * static_cast<float>(a_from[1]) };
			}
			void Recurse(std::uint32_t a_from, std::uint32_t a_to, const Line& a_line, const std::vector<std::uint32_t>& a_set)
			{
				const auto& p = *points;
				std::size_t farthest = 0;
				float best = std::abs(a_line.Side(p[a_set[0]]));
				for (std::size_t i = 1; i < a_set.size(); ++i)
					if (const float d = std::abs(a_line.Side(p[a_set[i]])); d > best)
						best = d, farthest = i;
				if (used >= nodes.size())
					return;
				const std::uint32_t k = used++;
				nodes[k] = { a_set[farthest], a_to };
				nodes[a_from].next = k;
				if (a_set.size() <= 1)
					return;
				const auto& f = p[a_set[farthest]];
				const Line l1 = Through(p[nodes[a_from].index], f);
				const Line l2 = Through(f, p[nodes[a_to].index]);
				std::vector<std::uint32_t> s1, s2;
				for (std::size_t i = 0; i < a_set.size(); ++i) {
					if (i == farthest)
						continue;
					if (l1.Side(p[a_set[i]]) > 0.0f)
						s1.push_back(a_set[i]);
					else if (l2.Side(p[a_set[i]]) > 0.0f)
						s2.push_back(a_set[i]);
				}
				if (!s1.empty())
					Recurse(a_from, k, l1, s1);
				if (!s2.empty())
					Recurse(k, a_to, l2, s2);
			}
			std::uint32_t Build(const std::array<std::array<std::int32_t, 2>, 8>& a_points, std::array<std::uint32_t, 8>& a_out)
			{
				points = &a_points;
				const auto& p = a_points;
				nodes[0].index = nodes[1].index = 0;
				for (std::uint32_t i = 1; i < 8; ++i) {
					if (p[i][0] < p[nodes[0].index][0])
						nodes[0].index = i;
					if (p[i][0] > p[nodes[1].index][0])
						nodes[1].index = i;
				}
				nodes[0].next = 1;
				nodes[1].next = 0;
				used = 2;
				const Line line = Through(p[nodes[0].index], p[nodes[1].index]);
				std::vector<std::uint32_t> upper, lower;
				for (std::uint32_t i = 0; i < 8; ++i) {
					if (i == nodes[0].index || i == nodes[1].index)
						continue;
					const float side = line.Side(p[i]);
					if (side > 0.0f)
						upper.push_back(i);
					else if (side < 0.0f)
						lower.push_back(i);
				}
				if (!upper.empty())
					Recurse(0, 1, line, upper);
				if (!lower.empty())
					Recurse(1, 0, line, lower);
				std::uint32_t count = 0;
				a_out[count++] = nodes[0].index;
				for (std::uint32_t n = nodes[0].next; n != 0 && count < 9; n = nodes[n].next) {
					if (count >= a_out.size())
						return count + 1;  // more than eight: past any limit the caller takes
					a_out[count++] = nodes[n].index;
				}
				return count;
			}
		};

		// The box's faces (0x1419d2680): two triangles each; the plane is the first three, the quad (t0, t1, t2, t5).
		constexpr std::array<std::array<std::uint32_t, 6>, 6> kBoxFaces{ { { 0, 1, 2, 0, 2, 3 }, { 5, 1, 0, 5, 0, 4 }, { 3, 2, 6, 3, 6, 7 }, { 6, 5, 4, 4, 6, 7 },
			{ 0, 3, 7, 0, 7, 4 }, { 2, 1, 5, 2, 5, 6 } } };

		/** @brief Calls slot a_slot of a_object's engine vtable with a pointer argument. */
		template <class R, class A>
		R CallVirtual(const void* a_object, std::size_t a_slot, const A* a_argument)
		{
			using Fn = R (*)(const void*, const A*);
			return (*reinterpret_cast<Fn const* const*>(a_object))[a_slot](a_object, a_argument);
		}
	}

	PortalViews& PortalViews::Get()
	{
		static PortalViews instance;
		return instance;
	}

	const PortalViews::Program* PortalViews::RoomProgram(const void* a_room) const
	{
		const auto index = FindRoom(a_room);
		return index >= 0 ? &frame.rooms[index] : nullptr;
	}

	std::int32_t PortalViews::FindRoom(const void* a_room) const
	{
		// Match the visibility map, which returns the first entry inserted under a key.
		for (std::size_t i = 0; i < frame.roomKeys.size(); ++i)
			if (frame.roomKeys[i] == a_room)
				return static_cast<std::int32_t>(i);
		return -1;
	}

	std::uint32_t PortalViews::AddRoom(const void* a_room)
	{
		frame.roomKeys.push_back(a_room);
		frame.rooms.emplace_back();
		return static_cast<std::uint32_t>(frame.rooms.size() - 1);
	}

	void PortalViews::IndexGraph(const void* a_graph, bool a_roomsChanged, bool a_listsWritten)
	{
		// Each portal's shared node once: the graph's portals, then each room's in the graph's room order. Their programs follow the
		// rooms', then one for the always-render children. The portals are listed at every walk: the engine edits their rooms' lists in
		// code inlined into several functions, so no event names those edits.
		std::vector<SharedNode> nodes;
		nodes.reserve(sharedNodes.size());
		const auto add = [&](const void* a_portal) {
			const void* node = a_portal ? At<const void*>(a_portal, kPortalShared) : nullptr;
			if (node && std::none_of(nodes.begin(), nodes.end(), [&](const SharedNode& a_known) { return a_known.node == node; }))
				nodes.push_back({ node, { At<const void*>(a_portal, kPortalRoomA), At<const void*>(a_portal, kPortalRoomB) } });
		};
		ForList(a_graph, kGraphPortals, add);
		for (const void* room : roomList)
			if (room)
				ForList(room, kRoomPortals, add);
		bool changed = a_roomsChanged;
		if (a_roomsChanged || !sharedPrograms || nodes != sharedNodes) {
			auto programs = std::make_shared<Portals::RoomIndex>();
			const auto base = 1 + static_cast<std::uint32_t>(roomList.size());
			for (std::size_t k = 0; k < nodes.size(); ++k)
				programs->emplace(nodes[k].node, base + static_cast<std::uint32_t>(k));
			changed = changed || nodes.size() != sharedNodes.size();
			for (std::size_t k = 0; !changed && k < nodes.size(); ++k)
				changed = nodes[k].node != sharedNodes[k].node;
			sharedPrograms = std::move(programs);
			sharedNodes = std::move(nodes);
		}
		// The always-render list grows as the graph's pending list (+0x78) moves into it (FUN_140e15490), when a reference touches two
		// or more portals as it is placed.
		const auto* children = At<const void* const*>(a_graph, kGraphAlwaysRender);
		const std::uint32_t count = children ? At<std::uint32_t>(a_graph, kGraphAlwaysRenderCount) : 0;
		if (!alwaysRender || (a_listsWritten && (alwaysRenderList.size() != count || (count && !std::equal(alwaysRenderList.begin(), alwaysRenderList.end(), children))))) {
			alwaysRenderList.assign(children, children + count);
			auto set = std::make_shared<ankerl::unordered_dense::set<const void*>>();
			for (const void* child : alwaysRenderList)
				if (child)
					set->insert(child);
			alwaysRender = std::move(set);
			changed = true;
		}
		// The rooms' rebuild has bumped it already.
		if (changed && !a_roomsChanged)
			++graphVersion;
	}

	void PortalViews::BuildShared()
	{
		// DrawWorld_BuildSceneLists (AE 0x14064c3e0) and ShadowSceneNode::OnVisible (0x1414a05c0) go through every portal of each popped
		// room. The first time a shared node comes up, BuildSharedCompoundFrustum (0x1414a4a70) puts its frustum in the visibility map, and
		// BSPortalSharedNode::OnVisible (0x140e24740) culls the node's children through it in the process's cull mode. A shared node that
		// no popped room has a portal to is never culled into, so its children are not drawn.
		frame.shared.resize(sharedNodes.size());
		frame.sharedReached.assign(sharedNodes.size(), 0);
		if (!sharedPrograms)
			return;
		const auto base = 1 + static_cast<std::uint32_t>(roomList.size());
		const auto side = [&](const void* a_room) {
			return a_room ? PortalModel::SharedSide{ RoomProgram(a_room) } : PortalModel::SharedSide{ &frame.unbound, true, frame.visibleUnbound };
		};
		for (const void* room : frame.accumulated)
			Each(room, kRoomPortals, [&](const void* a_portal) {
				const auto* portal = a_portal ? Obj(a_portal) : nullptr;
				const void* node = portal ? At<const void*>(portal, kPortalShared) : nullptr;
				const auto it = node ? sharedPrograms->find(node) : sharedPrograms->end();
				if (it == sharedPrograms->end() || it->second < base || it->second - base >= frame.shared.size())
					return;
				const std::uint32_t k = it->second - base;
				if (frame.sharedReached[k])
					return;
				frame.sharedReached[k] = 1;
				PortalModel::SharedFrustum(frame.shared[k], side(At<const void*>(portal, kPortalRoomA)), side(At<const void*>(portal, kPortalRoomB)),
					{ camera.eye.x, camera.eye.y, camera.eye.z });
			});
	}

	void PortalViews::Reset(Program& a_program) const
	{
		PortalModel::Reset(a_program, { camera.eye.x, camera.eye.y, camera.eye.z });
	}

	void PortalViews::CopyMasked(Program& a_out, const Program& a_parent, const void* a_portal)
	{
		// FUN_140e33740: a set the portal lies wholly inside with no edge clipped is turned off for the child room.
		PortalModel::CopyMasked(a_out, a_parent, [&](const PlaneSet& a_set) {
			const bool inside = PortalVsSetEdges(a_portal, a_set);
			const auto& f = edgeFlags[a_portal];
			return inside && f[0] == 0 && f[1] == 0 && f[2] == 0 && f[3] == 0;
		});
	}

	PortalViews::Quad PortalViews::Corners(const void* a_object) const
	{
		// BSPortal::sub (0x140e230c0): A = hx * column 0, B = hy * column 2.
		const auto* a_quad = Obj(a_object);
		const float cx = At<float>(a_quad, kShapeCentre), cy = At<float>(a_quad, kShapeCentre + 4), cz = At<float>(a_quad, kShapeCentre + 8);
		const float hx = At<float>(a_quad, kShapeHalfX), hy = At<float>(a_quad, kShapeHalfY);
		const float ax = hx * M(a_quad, 0, 0), ay = hx * M(a_quad, 1, 0), az = hx * M(a_quad, 2, 0);
		const float bx = hy * M(a_quad, 0, 2), by = hy * M(a_quad, 1, 2), bz = hy * M(a_quad, 2, 2);
		const float sx = bx + ax, sy = by + ay, sz = bz + az;
		const float dx = ax - bx, dy = ay - by, dz = az - bz;
		return { Vec3{ sx + cx, sy + cy, sz + cz }, Vec3{ dx + cx, dy + cy, dz + cz }, Vec3{ cx - sx, cy - sy, cz - sz }, Vec3{ cx - dx, cy - dy, cz - dz } };
	}

	PortalViews::PlaneSet PortalViews::PortalPlanes(const void* a_quad, const Vec3& a_eye)
	{
		// FUN_140e233b0: the quad's plane, then its four edges through the camera. Slot 1 is the zero plane, off, and clipped edges are off.
		const auto c = Corners(a_quad);
		PlaneSet out;
		out.mask = 0x3F;
		const auto plane = [](const Vec3& a, const Vec3& b, const Vec3& d) { return PlaneFromPoints(a.x, a.y, a.z, b.x, b.y, b.z, d.x, d.y, d.z); };
		const auto p = plane(c[0], c[1], c[2]);
		if (Dist(p, a_eye.x, a_eye.y, a_eye.z) <= 0.0f) {
			out.plane[0] = p;
			out.plane[2] = plane(c[0], c[1], a_eye);
			out.plane[3] = plane(c[2], c[3], a_eye);
			out.plane[4] = plane(c[3], c[0], a_eye);
			out.plane[5] = plane(c[1], c[2], a_eye);
		} else {
			out.plane[0] = plane(c[1], c[0], c[2]);
			out.plane[2] = plane(c[1], c[0], a_eye);
			out.plane[3] = plane(c[3], c[2], a_eye);
			out.plane[4] = plane(c[0], c[3], a_eye);
			out.plane[5] = plane(c[2], c[1], a_eye);
		}
		out.mask &= ~2u;
		const auto& f = edgeFlags[a_quad];
		if (f[0] == 1)
			out.mask &= ~0x04u;
		if (f[1] == 1)
			out.mask &= ~0x08u;
		if (f[2] == 1)
			out.mask &= ~0x10u;
		if (f[3] == 1)
			out.mask &= ~0x20u;
		return out;
	}

	void PortalViews::AddPortal(Program& a_program, const void* a_portal)
	{
		// FUN_140e32710: a portal test against the portal's planes from the camera, all six on (off within 5 units of its plane).
		const auto c = Corners(a_portal);
		const auto p = PlaneFromPoints(c[0].x, c[0].y, c[0].z, c[1].x, c[1].y, c[1].z, c[2].x, c[2].y, c[2].z);
		const std::uint32_t s = a_program.freePlane;
		EmitTest(a_program, kPortalTest, s);
		const Vec3 eye{ a_program.eye[0], a_program.eye[1], a_program.eye[2] };
		auto& set = Grow(a_program, s);
		set = PortalPlanes(a_portal, eye);
		set.mask = std::abs(((p[1] * eye.y + p[0] * eye.x) + p[2] * eye.z) - p[3]) <= 5.0f ? 0u : 0x3Fu;
		++a_program.freePlane;
	}

	void PortalViews::AddPlane(Program& a_program, const void* a_plane)
	{
		// FUN_140e32a40: an occlusion plane, or with an accepted neighbour on the same side the linked pair.
		const void* links[4];
		for (std::size_t i = 0; i < 4; ++i)
			links[i] = At<const void*>(Obj(a_plane), kPlaneLinks[i]);
		const std::uint32_t type = (links[0] || links[2]) ? 2u : (links[1] || links[3]) ? 1u :
		                                                                                  0u;
		const void* neighbour = type == 1 ? (links[1] ? links[1] : links[3]) : (links[0] ? links[0] : links[2]);
		const Vec3 eye{ a_program.eye[0], a_program.eye[1], a_program.eye[2] };
		if (neighbour) {
			const auto side = [&](const void* a_quad) {
				const auto c = Corners(a_quad);
				const auto p = PlaneFromPoints(c[0].x, c[0].y, c[0].z, c[1].x, c[1].y, c[1].z, c[2].x, c[2].y, c[2].z);
				const float d = Dist(p, eye.x, eye.y, eye.z);
				return d < 0.0f ? 2 : d > 0.0f ? 1 :
				                                 0;
			};
			const int s1 = side(a_plane), s2 = side(neighbour);
			if (states[neighbour] == 1 && s1 == s2) {
				if (type == 2)
					return;
				const std::uint32_t s = a_program.freePlane;
				Emit(a_program, kAnd);
				EmitTest(a_program, kOccluderTest, s);
				EmitTest(a_program, kOccluderTest, s + 1);
				Emit(a_program, kOr);
				EmitTest(a_program, kOccluderTest, s + 2);
				EmitTest(a_program, kOccluderTest, s + 3);
				Emit(a_program, kClose);
				Emit(a_program, kClose);
				Grow(a_program, s + 3);
				const void* other = links[1] ? links[1] : links[3];
				a_program.sets[s] = PortalPlanes(a_plane, eye);
				a_program.sets[s + 2] = PortalPlanes(a_plane, eye);
				a_program.sets[s + 2].mask &= ~(links[1] ? 0x04u : 0x08u);
				a_program.sets[s + 1] = PortalPlanes(other, eye);
				a_program.sets[s + 3] = PortalPlanes(other, eye);
				a_program.sets[s + 3].mask &= ~(links[1] ? 0x08u : 0x10u);
				a_program.freePlane += 4;
				return;
			}
		}
		const std::uint32_t s = a_program.freePlane;
		EmitTest(a_program, kOccluderTest, s);
		Grow(a_program, s) = PortalPlanes(a_plane, eye);
		++a_program.freePlane;
	}

	bool PortalViews::AddBox(Program& a_program, const void* a_box)
	{
		// FUN_140e32fe0: OR(not wholly inside set 0, not wholly inside set 1); both sets copied, counted only when the box is valid.
		auto& scratch = boxes[a_box];
		const bool ok = BoxSilhouette(a_box, scratch);
		const std::uint32_t s = a_program.freePlane;
		Grow(a_program, s + 1);
		a_program.sets[s] = scratch.set[0];
		a_program.sets[s + 1] = scratch.set[1];
		if (ok) {
			if (a_program.ops.size() < a_program.freeOp + 8)
				a_program.ops.resize(a_program.freeOp + 16);
			auto& ops = a_program.ops;
			auto& n = a_program.freeOp;
			ops[n++].word = kOr;
			ops[n++].word = kOccluderTest;
			ops[n++].word = s;
			ops[n++].word = kOccluderTest;
			ops[n++].word = s + 1;
			ops[n++].word = kClose;
			a_program.freePlane += 2;
		}
		return ok;
	}

	void PortalViews::AddOccluderTop(Program& a_program, const void* a_occluder, bool& a_needOpen)
	{
		// FUN_140e32920: an occluder of the start room's or unbound space's frustum, opening the AND on the first one used.
		auto& state = states[a_occluder];
		if (!Plane(a_occluder)) {
			bool ok = false;
			const std::uint32_t stateBefore = state;
			const bool inView = state == 1 || (state == 0 && BoxInView(a_occluder));
			if (inView) {
				if (a_needOpen)
					Emit(a_program, kAnd);
				const std::uint32_t before = a_program.freeOp;
				ok = AddBox(a_program, a_occluder);
				if (a_needOpen) {
					if (a_program.freeOp == before)
						--a_program.freeOp;
					else
						a_needOpen = false;
				}
			}
			states[a_occluder] = ok ? 1 : 2;
			Note("      start occluder {} box: state {} -> {}", a_occluder, stateBefore, ok ? "added" : inView ? "silhouette invalid" :
																												 "not in view");
			return;
		}
		if (state == 2) {
			Note("      start occluder {} plane: state 2, skipped", a_occluder);
			return;
		}
		// An untested start-room plane is judged as Build judges graph planes, not by WithinFrustumDistFirst. That function has a rectangle
		// bug that accepts planes wholly outside the view (skyrim-engine-notes.md).
		if (state == 0 && !PlaneJudged(a_occluder)) {
			Note("      start occluder {} plane: state 0, judged out", a_occluder);
			return;
		}
		if (a_needOpen) {
			Emit(a_program, kAnd);
			a_needOpen = false;
		}
		// AddPlane may insert into states, so the reference is read first.
		const std::uint32_t was = state, at = a_program.freePlane;
		AddPlane(a_program, a_occluder);
		Note("      start occluder {} plane: state {}, added as sets {}..{}", a_occluder, was, at, a_program.freePlane - 1);
	}

	void PortalViews::AddOccluderRoom(Program& a_program, const void* a_occluder, const Program* a_parent)
	{
		// FUN_140e32860: an occluder of a room reached through a portal. A plane counts only once accepted this frame, and nothing in
		// the walk accepts one, so only graph planes accepted at Build take part.
		if (!Plane(a_occluder)) {
			bool ok = false;
			const std::uint32_t stateBefore = states[a_occluder];
			const bool passed = !a_parent || TestShapeProgram(*a_parent, a_occluder);
			if (passed)
				ok = AddBox(a_program, a_occluder);
			states[a_occluder] = ok ? 1 : 2;
			Note("          room occluder {} box: state {} -> {}", a_occluder, stateBefore, ok ? "added" : passed ? "silhouette invalid" :
																													"parent program fails it");
			return;
		}
		if (const std::uint32_t state = states[a_occluder]; state != 1) {
			Note("          room occluder {} plane: state {}, skipped", a_occluder, state);
			return;
		}
		if (a_parent && !TestQuadProgram(*a_parent, a_occluder)) {
			Note("          room occluder {} plane: state 1, parent program fails it", a_occluder);
			return;
		}
		const std::uint32_t at = a_program.freePlane;
		AddPlane(a_program, a_occluder);
		Note("          room occluder {} plane: state 1, added as sets {}..{}", a_occluder, at, a_program.freePlane - 1);
	}

	bool PortalViews::QuadVsSet(const PlaneSet& a_set, const Quad& a_quad, Flags& a_flags)
	{
		// FUN_140e164e0: whether the quad meets the frustum, and which edges are clipped (written unless wholly outside a plane).
		std::array<std::uint32_t, 4> outside{};
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			std::uint32_t count = 0;
			for (std::uint32_t j = 0; j < 4; ++j)
				if (Dist(a_set.plane[p], a_quad[j].x, a_quad[j].y, a_quad[j].z) < 0.0f) {
					outside[j] |= 1u << p;
					++count;
				}
			if (count == 4)
				return false;
		}
		constexpr std::array<std::array<std::uint32_t, 2>, 4> kEdges{ { { 0, 1 }, { 3, 2 }, { 0, 3 }, { 2, 1 } } };
		for (std::uint32_t e = 0; e < 4; ++e) {
			const auto& a = a_quad[kEdges[e][0]];
			const auto& b = a_quad[kEdges[e][1]];
			const std::uint32_t oa = outside[kEdges[e][0]], ob = outside[kEdges[e][1]];
			std::uint8_t flag = 0;
			if (oa & ob) {
				flag = 1;
			} else {
				const std::uint32_t x = oa ^ ob;
				bool visible = x == 0;
				for (std::uint32_t p = 0; p < 6 && !visible; ++p) {
					if (!((a_set.mask & x) >> p & 1))
						continue;
					const auto& n = a_set.plane[p];
					const float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
					const float den = (n[0] * dx + n[1] * dy) + n[2] * dz;
					if (den == 0.0f)
						continue;
					const float t = (((n[0] * n[3] - a.x) * n[0] + (n[1] * n[3] - a.y) * n[1]) + (n[2] * n[3] - a.z) * n[2]) / den;
					if (!(0.0f <= t && t <= 1.0f))
						continue;
					const float hx = dx * t + a.x, hy = dy * t + a.y, hz = dz * t + a.z;
					visible = true;
					for (std::uint32_t q = 0; q < 6; ++q)
						if (q != p && ((a_set.mask >> q) & 1) && Dist(a_set.plane[q], hx, hy, hz) < 0.0f)
							visible = false;
				}
				flag = visible ? 0 : 1;
			}
			a_flags[e] = flag;
		}
		if (a_flags[0] == 0 || a_flags[1] == 0 || a_flags[2] == 0 || a_flags[3] == 0)
			return true;
		// Every edge clipped: does the frustum's axis pierce the quad, or a diagonal cross a side plane inside the frustum?
		const auto& n0 = a_set.plane[0];
		const float p0x = n0[0] * n0[3], p0y = n0[1] * n0[3], p0z = n0[2] * n0[3];
		const float dirx = (p0x + n0[0]) - p0x, diry = (p0y + n0[1]) - p0y, dirz = (p0z + n0[2]) - p0z;
		const auto& q = a_quad;
		const auto normal = PlaneFromPoints(q[0].x, q[0].y, q[0].z, q[1].x, q[1].y, q[1].z, q[2].x, q[2].y, q[2].z);
		const float den = (normal[1] * diry + normal[0] * dirx) + normal[2] * dirz;
		if (den != 0.0f) {
			const float t = (((q[0].y - p0y) * normal[1] + (q[0].x - p0x) * normal[0]) + (q[0].z - p0z) * normal[2]) / den;
			if (t > 0.0f) {
				const float hx = dirx * t + p0x, hy = diry * t + p0y, hz = dirz * t + p0z;
				const float cx = (((q[1].x + q[0].x) + q[2].x) + q[3].x) * 0.25f, cy = (((q[1].y + q[0].y) + q[2].y) + q[3].y) * 0.25f,
							cz = (((q[1].z + q[0].z) + q[2].z) + q[3].z) * 0.25f;
				const auto unit = [](float x, float y, float z, float& length) {
					length = std::sqrt((y * y + x * x) + z * z);
					if (length <= 1e-6f)
						return std::array<float, 3>{ 0.0f, 0.0f, 0.0f };
					const float inverse = 1.0f / length;
					return std::array<float, 3>{ x * inverse, y * inverse, z * inverse };
				};
				float lu = 0.0f, lv = 0.0f;
				const auto u = unit(q[2].x - q[1].x, q[2].y - q[1].y, q[2].z - q[1].z, lu);
				const auto v = unit(q[1].x - q[0].x, q[1].y - q[0].y, q[1].z - q[0].z, lv);
				const float rx = hx - cx, ry = hy - cy, rz = hz - cz;
				if (std::abs((u[1] * ry + u[0] * rx) + u[2] * rz) <= lu * 0.5f && std::abs((v[1] * ry + v[0] * rx) + v[2] * rz) <= lv * 0.5f)
					return true;
			}
		}
		// FUN_140e16390 on the diagonals against the side planes.
		const auto crosses = [&](const Vec3& a, const Vec3& b, const std::array<float, 4>& pl) {
			const float den2 = (pl[0] * (b.x - a.x) + pl[1] * (b.y - a.y)) + pl[2] * (b.z - a.z);
			if (den2 == 0.0f)
				return false;
			const float t = (pl[3] - ((pl[0] * a.x + pl[1] * a.y) + pl[2] * a.z)) / den2;
			if (!(0.0f <= t && t <= 1.0f))
				return false;
			const float x = (b.x - a.x) * t + a.x, y = (b.y - a.y) * t + a.y, z = (b.z - a.z) * t + a.z;
			for (std::uint32_t p = 0; p < 6; ++p)
				if (((a_set.mask >> p) & 1) && !(Dist(a_set.plane[p], x, y, z) > -0.001f))
					return false;
			return true;
		};
		for (std::uint32_t p = 2; p < 6; ++p)
			if (crosses(q[0], q[2], a_set.plane[p]) || crosses(q[1], q[3], a_set.plane[p]))
				return true;
		return false;
	}

	bool PortalViews::AllCornersInside(const Quad& a_quad, const PlaneSet& a_set)
	{
		// FUN_140e23cf0.
		for (std::uint32_t p = 0; p < 6; ++p)
			if ((a_set.mask >> p) & 1)
				for (const auto& c : a_quad)
					if (Dist(a_set.plane[p], c.x, c.y, c.z) < 0.0f)
						return false;
		return true;
	}

	bool PortalViews::PortalVsSetEdges(const void* a_portal, const PlaneSet& a_set)
	{
		// FUN_140e23a50: false when the portal is wholly outside a plane; the edge flags from the corners' outside masks.
		const auto c = Corners(a_portal);
		std::array<std::uint32_t, 4> m{};
		bool result = true;
		for (std::uint32_t k = 0; k < 6; ++k) {
			if (!((a_set.mask >> k) & 1))
				continue;
			bool all = true;
			for (std::uint32_t j = 0; j < 4; ++j) {
				const bool out = Dist(a_set.plane[k], c[j].x, c[j].y, c[j].z) < 0.0f;
				m[j] |= (out ? 1u : 0u) << k;
				all = all && out;
			}
			if (all)
				result = false;
		}
		auto& f = edgeFlags[a_portal];
		f[0] = (m[1] & m[0]) != 0;
		f[1] = (m[3] & m[2]) != 0;
		f[2] = (m[3] & m[0]) != 0;
		f[3] = (m[2] & m[1]) != 0;
		return result;
	}

	bool PortalViews::WithinFrustumDistFirst(const void* a_quad, const PlaneSet& a_planes, const Vec3& a_eye)
	{
		// BSOcclusionPlane::WithinFrustumDistFirst (0x140e23e10). A camera within 5 units of a portal's plane and over it sees the portal.
		const auto c = Corners(a_quad);
		const auto p = PlaneFromPoints(c[0].x, c[0].y, c[0].z, c[1].x, c[1].y, c[1].z, c[2].x, c[2].y, c[2].z);
		const float dP = ((a_eye.x * p[0] + a_eye.y * p[1]) + a_eye.z * p[2]) - p[3];
		const float px = p[0] * -dP + a_eye.x, py = p[1] * -dP + a_eye.y, pz = p[2] * -dP + a_eye.z;
		const auto& n0 = a_planes.plane[0];
		const float dN = ((n0[0] * a_eye.x + n0[1] * a_eye.y) + n0[2] * a_eye.z) - n0[3];
		const auto inRect = [&]() {
			const auto* q = Obj(a_quad);
			const float rx = px - At<float>(q, kShapeCentre), ry = py - At<float>(q, kShapeCentre + 4), rz = pz - At<float>(q, kShapeCentre + 8);
			const float u = (rx * M(q, 1, 0) + ry * M(q, 1, 1)) + rz * M(q, 1, 2);
			const float v = (rx * M(q, 2, 0) + ry * M(q, 2, 1)) + rz * M(q, 2, 2);
			return std::abs(u) <= At<float>(q, kShapeHalfX) && std::abs(v) <= At<float>(q, kShapeHalfY);
		};
		const float s = dP + dN;
		if (-5.0f <= s && s < 5.0f && inRect()) {
			dump.viewHow = "near its plane";
			return IsPortal(a_quad);
		}
		bool visible = QuadVsSet(a_planes, c, edgeFlags[a_quad]);
		dump.viewHow = visible ? "quad in view" : "quad outside";
		if (!visible && dN < ((n0[0] * px + n0[1] * py) + n0[2] * pz) - n0[3]) {
			visible = inRect();
			dump.viewHow = visible ? "rescued by its rectangle" : "quad outside, not rescued";
		}
		return visible;
	}

	bool PortalViews::PlaneJudged(const void* a_plane)
	{
		// FUN_1414a8ba0, HighActorCuller::Operate's occluder test, which judges every untested graph occluder before Main::Update's walk.
		// It tests the eye-relative corners (FUN_140e23920) and takes a one-sided plane only with the eye behind it (FUN_140e242d0).
		const auto c = Corners(a_plane);
		const auto& e = camera.eye;
		Quad relative;
		for (std::size_t i = 0; i < 4; ++i)
			relative[i] = { c[i].x - e.x, c[i].y - e.y, c[i].z - e.z };
		const bool inView = QuadVsSet(camera.relative, relative, edgeFlags[a_plane]);
		if (At<std::uint8_t>(Obj(a_plane), kPlaneTwoSided) != 0)
			return inView;
		const auto p = PlaneFromPoints(c[0].x, c[0].y, c[0].z, c[1].x, c[1].y, c[1].z, c[2].x, c[2].y, c[2].z);
		return inView && Dist(p, e.x, e.y, e.z) < 0.0f;
	}

	bool PortalViews::TestQuadProgram(const Program& a_program, const void* a_quad)
	{
		// FUN_140e322e0: the program run on a quad (portal tests write its edge flags).
		if (a_program.freeOp == 0)
			return true;
		const auto corners = Corners(a_quad);
		std::uint32_t i = a_program.firstOp;
		for (std::uint32_t guard = 0; guard < 4096 && i < a_program.ops.size(); ++guard) {
			const std::uint32_t t = a_program.ops[i].word;
			if (t == 2 || t == 3)
				return t == 2;
			bool result = false;
			if (IsTest(t) && i + 1 < a_program.ops.size()) {
				const std::uint32_t s = a_program.ops[i + 1].word;
				const PlaneSet& set = s < a_program.sets.size() ? a_program.sets[s] : PlaneSet{};
				result = t == kPortalTest ? QuadVsSet(set, corners, edgeFlags[a_quad]) : !AllCornersInside(corners, set);
			}
			i = result ? a_program.ops[i].yes : a_program.ops[i].no;
		}
		return true;
	}

	bool PortalViews::TestShapeProgram(const Program& a_program, const void* a_box) const
	{
		// FUN_140e32400: the program run on a box's bound shape (its WithinFrustum, vfunc 0x29, and CompletelyWithinFrustum, 0x2A).
		const void* shape = At<const void*>(Obj(a_box), kBoxBound);
		if (a_program.freeOp == 0 || !shape)
			return true;
		std::uint32_t i = a_program.firstOp;
		for (std::uint32_t guard = 0; guard < 4096 && i < a_program.ops.size(); ++guard) {
			const std::uint32_t t = a_program.ops[i].word;
			if (t == 2 || t == 3)
				return t == 2;
			bool result = false;
			if (IsTest(t) && i + 1 < a_program.ops.size()) {
				const std::uint32_t s = a_program.ops[i + 1].word;
				const PlaneSet set = s < a_program.sets.size() ? a_program.sets[s] : PlaneSet{};
				result = t == kPortalTest ? ShapeWithin(shape, set, false) : !ShapeWithin(shape, set, true);
			}
			i = result ? a_program.ops[i].yes : a_program.ops[i].no;
		}
		return true;
	}

	bool PortalViews::BoxInView(const void* a_box) const
	{
		// FUN_140e21750: false with the camera inside, wholly outside a view plane, or with no overlap on the box's axes.
		const auto* box = Obj(a_box);
		const void* shape = At<const void*>(box, kBoxBound);
		const RE::NiPoint3 eye{ camera.eye.x, camera.eye.y, camera.eye.z };
		if (shape && ShapeContains(shape, eye))
			return false;
		const auto k = BoxCorners(box);
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((camera.view.mask >> p) & 1))
				continue;
			bool all = true;
			for (const auto& c : k)
				all = all && ((camera.view.plane[p][0] * c.x + camera.view.plane[p][1] * c.y) + camera.view.plane[p][2] * c.z) - camera.view.plane[p][3] < 0.0f;
			if (all)
				return false;
		}
		const auto* cam = camera.camera;
		const auto r = [&](std::uint32_t a_row, std::uint32_t a_column) { return At<float>(cam, kCameraRotation + 4 * (3 * a_row + a_column)); };
		const float right = At<float>(cam, kCameraFrustum + 4), top = At<float>(cam, kCameraFrustum + 8);
		const float distances[2]{ At<float>(cam, kCameraFrustum + 0x10), At<float>(cam, kCameraFrustum + 0x14) };
		const V relative{ camera.eye.x - At<float>(box, kShapeCentre), camera.eye.y - At<float>(box, kShapeCentre + 4), camera.eye.z - At<float>(box, kShapeCentre + 8) };
		float lo[3]{ FLT_MAX, FLT_MAX, FLT_MAX }, hi[3]{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		for (const float d : distances)
			for (const float su : { 1.0f, -1.0f })
				for (const float sr : { 1.0f, -1.0f }) {
					V p{};
					for (std::uint32_t i = 0; i < 3; ++i)
						(&p.x)[i] = ((r(i, 0) + right * r(i, 2) * sr) + top * r(i, 1) * su) * d + (&relative.x)[i];
					for (std::uint32_t a = 0; a < 3; ++a) {
						const float projected = (p.x * M(box, 0, a) + p.y * M(box, 1, a)) + p.z * M(box, 2, a);
						lo[a] = std::min(lo[a], projected);
						hi[a] = std::max(hi[a], projected);
					}
				}
		for (std::uint32_t a = 0; a < 3; ++a) {
			const float e = At<float>(box, 0x48 + 4 * a);
			if (e < lo[a] || hi[a] < -e)
				return false;
		}
		return true;
	}

	bool PortalViews::BoxSilhouette(const void* a_box, BoxScratch& a_scratch)
	{
		// FUN_140e21090: cached while the box's state is set this frame. Else the silhouette planes from the projected corners' hull.
		if (const auto it = states.find(a_box); it != states.end() && it->second != 0)
			return it->second == 1;
		const auto k = BoxCorners(Obj(a_box));
		const auto* cam = camera.camera;
		const float* m = &At<float>(cam, kCameraWorldToCam);
		const float vl = At<float>(cam, kCameraViewport), vr = At<float>(cam, kCameraViewport + 4), vt = At<float>(cam, kCameraViewport + 8),
					vb = At<float>(cam, kCameraViewport + 12);
		const auto rot = [&](std::uint32_t a_row, std::uint32_t a_column) { return At<float>(cam, kCameraRotation + 4 * (3 * a_row + a_column)); };
		const V forward{ rot(0, 0), rot(1, 0), rot(2, 0) };
		const float nearDistance = At<float>(cam, kCameraFrustum + 0x10);
		float x = 0.0f, y = 0.0f;
		const auto project = [&](const V& p) {
			// FUN_140d2c5b0 (WorldPtToScreen): on failure x, y keep the last corner's.
			const float w = std::abs(((p.x * m[12] + p.y * m[13]) + p.z * m[14]) + m[15]);
			if (w <= 1e-5f)
				return;
			const float inverse = 1.0f / w;
			const float sx = (((p.y * m[1] + p.x * m[0]) + p.z * m[2]) + m[3]) * inverse;
			const float sy = (((m[5] * p.y + m[4] * p.x) + m[6] * p.z) + m[7]) * inverse;
			x = (vr - vl) * 0.5f * sx + (vr + vl) * 0.5f;
			y = (vt - vb) * 0.5f * sy + (vt + vb) * 0.5f;
		};
		std::array<std::array<std::int32_t, 2>, 8> points{};
		float nearest = FLT_MAX;
		for (std::uint32_t i = 0; i < 8; ++i) {
			project({ k[i].x, k[i].y, k[i].z });
			points[i] = { Ceil(x * 1024.0f), Ceil(y * 1024.0f) };
			const float d = (((k[i].y - camera.eye.y) * forward.y + (k[i].x - camera.eye.x) * forward.x) + (k[i].z - camera.eye.z) * forward.z) - nearDistance;
			nearest = std::min(d, nearest);
		}
		if (nearest < 0.0f) {
			const V offset = Scale(forward, nearest * 1.1f);
			for (std::uint32_t i = 0; i < 8; ++i) {
				project(Sub(k[i], offset));
				points[i] = { Ceil(x * 1024.0f), Ceil(y * 1024.0f) };
			}
		}
		Hull hull;
		a_scratch.hullCount = hull.Build(points, a_scratch.hull);
		if (a_scratch.hullCount > 6)
			return false;
		a_scratch.set[0].mask = a_scratch.set[1].mask = 0;
		std::uint32_t s = 0, j = 0;
		const auto put = [&](const std::array<float, 4>& a_plane) {
			a_scratch.set[s].mask |= 1u << j;
			a_scratch.set[s].plane[j] = a_plane;
			if (++j >= 6)
				++s, j = 0;
		};
		const auto count = a_scratch.hullCount;
		for (std::uint32_t i = 0; i < count; ++i) {
			const V a = k[a_scratch.hull[i]], b = k[a_scratch.hull[(i + 1) % count]];
			const V e{ (a.x - camera.eye.x) + a.x, (a.y - camera.eye.y) + a.y, (a.z - camera.eye.z) + a.z };
			put(PlaneFromPoints(a.x, a.y, a.z, e.x, e.y, e.z, b.x, b.y, b.z));
		}
		for (std::uint32_t f = 0; f < 6; ++f) {
			const auto& t = kBoxFaces[f];
			const auto plane = PlaneFromPoints(k[t[0]].x, k[t[0]].y, k[t[0]].z, k[t[1]].x, k[t[1]].y, k[t[1]].z, k[t[2]].x, k[t[2]].y, k[t[2]].z);
			if (Dist(plane, camera.eye.x, camera.eye.y, camera.eye.z) > 0.0f) {
				a_scratch.face[f] = -1;
			} else {
				a_scratch.face[f] = static_cast<std::int32_t>((s << 8) | j);
				put(plane);
			}
		}
		return BoxRefine(a_box, a_scratch);
	}

	bool PortalViews::BoxRefine(const void* a_box, BoxScratch& a_scratch) const
	{
		// FUN_140e22220: the silhouette edges the camera-relative frustum clips taken off; valid when a back face meets it.
		const auto& g = camera.relative;
		const auto k = BoxCorners(Obj(a_box));
		std::array<V, 8> rel{};
		for (std::uint32_t i = 0; i < 8; ++i)
			rel[i] = Sub(k[i], { camera.eye.x, camera.eye.y, camera.eye.z });
		const auto count = a_scratch.hullCount;
		std::array<std::uint32_t, 8> outside{};
		bool allOutside = false;
		for (std::uint32_t p = 0; p < 6 && !allOutside; ++p) {
			if (!((g.mask >> p) & 1))
				continue;
			bool all = true;
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& c = rel[a_scratch.hull[i]];
				if (Dist(g.plane[p], c.x, c.y, c.z) < 0.0f)
					outside[i] |= 1u << p;
				else
					all = false;
			}
			allOutside = all;
		}
		if (!allOutside) {
			for (std::uint32_t i = 0; i < count; ++i) {
				const std::uint32_t next = (i + 1) % count;
				const auto& a = rel[a_scratch.hull[i]];
				const auto& b = rel[a_scratch.hull[next]];
				auto& set = a_scratch.set[i / 6];
				const std::uint32_t bit = 1u << (i % 6);
				bool visible;
				if (outside[i] & outside[next]) {
					visible = false;
				} else {
					const std::uint32_t x = outside[i] ^ outside[next];
					visible = x == 0;
					for (std::uint32_t p = 0; p < 6 && !visible; ++p) {
						if (!(((g.mask & x) >> p) & 1))
							continue;
						const auto& n = g.plane[p];
						const float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
						const float den = (n[0] * dx + n[1] * dy) + n[2] * dz;
						if (den == 0.0f)
							continue;
						const float t = (((n[0] * n[3] - a.x) * n[0] + (n[1] * n[3] - a.y) * n[1]) + (n[2] * n[3] - a.z) * n[2]) / den;
						if (!(0.0f <= t && t <= 1.0f))
							continue;
						visible = true;
						const float hx = dx * t + a.x, hy = dy * t + a.y, hz = dz * t + a.z;
						for (std::uint32_t q = 0; q < 6; ++q)
							if (q != p && ((g.mask >> q) & 1) && Dist(g.plane[q], hx, hy, hz) < 0.0f)
								visible = false;
					}
				}
				set.mask = visible ? (set.mask | bit) : (set.mask & ~bit);
			}
		}
		bool valid = false;
		for (std::uint32_t f = 0; f < 6; ++f) {
			if (a_scratch.face[f] == -1)
				continue;
			const auto& t = kBoxFaces[f];
			const Quad quad{ Vec3{ rel[t[0]].x, rel[t[0]].y, rel[t[0]].z }, Vec3{ rel[t[1]].x, rel[t[1]].y, rel[t[1]].z }, Vec3{ rel[t[2]].x, rel[t[2]].y, rel[t[2]].z },
				Vec3{ rel[t[5]].x, rel[t[5]].y, rel[t[5]].z } };
			Flags scratch{};
			if (QuadVsSet(g, quad, scratch))
				valid = true;
		}
		return valid;
	}

	void PortalViews::Walk(const void* a_graph, const void* a_startRoom, bool a_isFirst)
	{
		// FUN_1414a41e0: a FIFO over the rooms from the start (or unbound space), each portal crossed once.
		if (a_isFirst)
			frame.visibleUnbound = false;
		if (dump.active)
			Note("  walk {} from {}{}", dump.walks++, RoomLabel(a_startRoom), a_isFirst ? " (first)" : "");
		Reset(frame.unbound);
		std::deque<const void*> queue;
		if (!a_startRoom) {
			if (Count(a_graph, kGraphOccluders) != 0) {
				bool needOpen = true;
				Each(a_graph, kGraphOccluders, [&](const void* a_occluder) {
					if (a_occluder)
						AddOccluderTop(frame.unbound, a_occluder, needOpen);
				});
				if (!needOpen)
					Emit(frame.unbound, kClose);
			}
			queue.push_back(nullptr);
		} else {
			Program start;
			Reset(start);
			bool needOpen = true;
			if (Count(a_startRoom, kRoomOccluders) != 0) {
				Each(a_startRoom, kRoomOccluders, [&](const void* a_occluder) {
					if (a_occluder)
						AddOccluderTop(start, a_occluder, needOpen);
				});
				if (!needOpen)
					Emit(start, kClose);
			}
			if (FindRoom(a_startRoom) < 0) {
				Note("    start program: {} ops {} sets", start.freeOp, start.freePlane);
				frame.rooms[AddRoom(a_startRoom)] = std::move(start);
			} else {
				Note("    start room already reached: its program ({} ops {} sets) kept, this walk's start program ({} ops) dropped",
					frame.rooms[FindRoom(a_startRoom)].freeOp, frame.rooms[FindRoom(a_startRoom)].freePlane, start.freeOp);
			}
			queue.push_back(a_startRoom);
		}
		while (!queue.empty()) {
			const void* room = queue.front();
			queue.pop_front();
			std::uint32_t index = 0;
			const bool unbound = room == nullptr;
			if (unbound) {
				frame.visibleUnbound = true;
			} else {
				if (std::find(frame.accumulated.begin(), frame.accumulated.end(), room) == frame.accumulated.end())
					frame.accumulated.push_back(room);
				const auto found = FindRoom(room);
				if (found < 0)
					continue;
				index = static_cast<std::uint32_t>(found);
			}
			Finalize(ProgramAt(index, unbound));
			if (dump.active) {
				const Program& p = ProgramAt(index, unbound);
				Note("    pop {}: {} ops {} sets{}", RoomLabel(room), p.freeOp, p.freePlane, p.skipView ? ", skipView" : "");
			}
			const void* owner = unbound ? a_graph : room;
			Each(owner, unbound ? kGraphPortals : kRoomPortals, [&](const void* a_portal) {
				if (!a_portal)
					return;
				const auto* portal = Obj(a_portal);
				const void* shared = At<const void*>(portal, kPortalShared);
				// The far side as the crossing below picks it, for the dump's lines.
				const auto beyond = [&] {
					const void* a = At<const void*>(portal, kPortalRoomA);
					return RoomLabel(a == room ? At<const void*>(portal, kPortalRoomB) : a);
				};
				if (crossed.contains(shared)) {
					if (dump.active)
						Note("      portal {} (shared {}) to {}: already crossed", a_portal, shared, beyond());
					return;
				}
				{
					const Program& from = ProgramAt(index, unbound);
					// The process's vfunc 0xD8: the camera's WithinFrustumDistFirst, a light's sphere (ParabolicVisible).
					dump.viewHow = from.skipView ? "skipped (skipView)" : "";
					if (!from.skipView && !(parabolic ? ParabolicVisible(*parabolic, a_portal) : WithinFrustumDistFirst(a_portal, camera.view, camera.eye))) {
						if (dump.active)
							Note("      portal {} (shared {}) to {}: view test fails ({})", a_portal, shared, beyond(), dump.viewHow);
						return;
					}
					if (!TestQuadProgram(from, a_portal)) {
						if (dump.active)
							Note("      portal {} (shared {}) to {}: view test passes ({}), program fails it", a_portal, shared, beyond(), dump.viewHow);
						return;
					}
				}
				const void* other = At<const void*>(portal, kPortalRoomA);
				if (other == room) {
					other = At<const void*>(portal, kPortalRoomB);
					if (other == room)
						return;
				}
				if (dump.active) {
					const auto& f = edgeFlags[a_portal];
					const auto* g = reinterpret_cast<const std::uint8_t*>(portal) + 0xF0;
					Note("      portal {} (shared {}) to {}: view test passes ({}), program passes; edge flags {}{}{}{}, the engine's {}{}{}{}{}", a_portal, shared,
						RoomLabel(other), dump.viewHow, f[0], f[1], f[2], f[3], g[0], g[1], g[2], g[3], other == a_startRoom ? "; the start room, not queued" : "");
				}
				if (other != a_startRoom) {
					queue.push_back(other);
					if (!other)
						BuildUnbound(index, unbound, a_portal, a_graph);
					else
						BuildRoom(other, index, unbound, a_portal, a_startRoom);
				}
				crossed.insert(shared);
			});
		}
	}

	void PortalViews::BuildRoom(const void* a_room, std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal, [[maybe_unused]] const void* a_startRoom)
	{
		const std::uint32_t occluders = Count(a_room, kRoomOccluders);
		std::int32_t found = FindRoom(a_room);
		if (found >= 0 && frame.rooms[found].freeOp != 0) {
			// Reached again: another path ORed in, the parent whole (no operator limit, no masking).
			auto& g = frame.rooms[found];
			const Program& f = ProgramAt(a_parent, a_parentUnbound);
			ReopenAsOr(g);
			const bool andOpen = f.freeOp != 0 || occluders != 0;
			if (andOpen)
				Emit(g, kAnd);
			if (f.freeOp != 0)
				Merge(g, f);
			AddPortal(g, a_portal);
			Each(a_room, kRoomOccluders, [&](const void* a_occluder) {
				if (a_occluder)
					AddOccluderRoom(g, a_occluder, &f);
			});
			Emit(g, kClose);
			if (andOpen)
				Emit(g, kClose);
			if (dump.active)
				Note("        {} reached again from {}: this path ORed in ({} parent ops); now {} ops {} sets", RoomLabel(a_room),
					a_parentUnbound ? RoomLabel(nullptr) : RoomLabel(frame.roomKeys[a_parent]), f.freeOp, g.freeOp, g.freePlane);
			return;
		}
		const bool emptyBefore = found >= 0;
		if (found < 0)
			found = static_cast<std::int32_t>(AddRoom(a_room));
		auto& g = frame.rooms[found];
		const Program& f = ProgramAt(a_parent, a_parentUnbound);
		Reset(g);
		// The operator limit: a parent of 26 operators or more is dropped (the child then skips the view test).
		const Program* parent = f.freeOp <= 0x19 ? &f : nullptr;
		const bool andOpen = (parent && parent->freeOp != 0) || occluders != 0;
		if (andOpen)
			Emit(g, kAnd);
		if (parent && parent->freeOp != 0) {
			CopyMasked(temp, *parent, a_portal);
			Merge(g, temp);
		}
		AddPortal(g, a_portal);
		Each(a_room, kRoomOccluders, [&](const void* a_occluder) {
			if (a_occluder)
				AddOccluderRoom(g, a_occluder, parent);
		});
		if (andOpen) {
			if (g.freeOp == 1)
				Reset(g);
			else
				Emit(g, kClose);
		}
		const auto& flags = edgeFlags[a_portal];
		const bool unclipped = flags[0] == 0 && flags[1] == 0 && flags[2] == 0 && flags[3] == 0;
		if (!parent || parent->skipView)
			g.skipView = true;
		else if (parent->freeOp == 0 && unclipped)
			g.skipView = true;
		if (dump.active)
			Note("        {} {} from {}: parent {} ops{}; now {} ops {} sets{}; the portal set's edge flags {}{}{}{}", RoomLabel(a_room),
				emptyBefore ? "reached again with an empty program, built as new" : "reached", a_parentUnbound ? RoomLabel(nullptr) : RoomLabel(frame.roomKeys[a_parent]), f.freeOp,
				parent ? "" : " (26 or more: dropped)", g.freeOp, g.freePlane, g.skipView ? ", skipView" : "", flags[0], flags[1], flags[2], flags[3]);
	}

	void PortalViews::BuildUnbound(std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal, const void* a_graph)
	{
		auto& u = frame.unbound;
		const Program& f = ProgramAt(a_parent, a_parentUnbound);
		const std::uint32_t occluders = Count(a_graph, kGraphOccluders);
		const bool andOpen = f.freeOp != 0 || occluders != 0;
		if (u.freeOp == 0) {
			if (andOpen)
				Emit(u, kAnd);
			if (f.freeOp != 0) {
				CopyMasked(temp, f, a_portal);
				Merge(u, temp);
			}
			AddPortal(u, a_portal);
			Each(a_graph, kGraphOccluders, [&](const void* a_occluder) {
				if (a_occluder)
					AddOccluderRoom(u, a_occluder, &f);
			});
			if (andOpen)
				Emit(u, kClose);
			const auto& flags = edgeFlags[a_portal];
			if (f.freeOp == 0 && flags[0] == 0 && flags[1] == 0 && flags[2] == 0 && flags[3] == 0)
				u.skipView = true;
			if (dump.active)
				Note("        unbound reached from {}: parent {} ops; now {} ops {} sets{}", a_parentUnbound ? RoomLabel(nullptr) : RoomLabel(frame.roomKeys[a_parent]),
					f.freeOp, u.freeOp, u.freePlane, u.skipView ? ", skipView" : "");
		} else {
			ReopenAsOr(u);
			if (andOpen)
				Emit(u, kAnd);
			if (f.freeOp != 0)
				Merge(u, f);
			AddPortal(u, a_portal);
			Each(a_graph, kGraphOccluders, [&](const void* a_occluder) {
				if (a_occluder)
					AddOccluderRoom(u, a_occluder, &f);
			});
			Emit(u, kClose);
			if (andOpen)
				Emit(u, kClose);
			if (dump.active)
				Note("        unbound reached again from {}: this path ORed in; now {} ops {} sets", a_parentUnbound ? RoomLabel(nullptr) : RoomLabel(frame.roomKeys[a_parent]),
					u.freeOp, u.freePlane);
		}
	}

	void PortalViews::Build()
	{
		// FUN_1401a43c0 at the game camera, as the engine walks: its rooms answer the engine's questions (Main::IsRoomVisible,
		// SharesRoom, the shared nodes). The render side walks the graph's copy again
		// at the drawn camera (PortalViews::WalkCopy).
		DCLF_ZONE("CS.DCLF.PortalViews");
		walkThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
		frame.valid = false;
		frame.sceneFrame = Scene::FrameView::Get().SceneStep();
		graphCopy.reset();
		copyMs = 0.0;
		// Times the copy, the walk and the encode, rooms or none. Declared first, so it ends after the encode.
		struct TimeOnExit
		{
			PortalViews& self;
			LARGE_INTEGER start{};
			~TimeOnExit()
			{
				const std::uint32_t graphRooms = static_cast<std::uint32_t>(self.roomList.size());
				if (!self.frame.valid)
					return;
				LARGE_INTEGER end{};
				QueryPerformanceCounter(&end);
				static const double msPerTick = Reports::MsPerTick();
				const auto* context = self.mainContext.get();
				self.walkReport.Add(static_cast<double>(end.QuadPart - start.QuadPart) * msPerTick, self.copyMs, static_cast<std::uint32_t>(self.frame.roomKeys.size()),
					graphRooms, context ? context->programs.size() : 0, self.graphCopy.get());
			}
		} timeOnExit{ *this };
		QueryPerformanceCounter(&timeOnExit.start);
		// Always encode on exit, even with no programs, so FadeStateCS, BuildDraws and the checks read this frame's words.
		struct EncodeOnExit
		{
			PortalViews& self;
			~EncodeOnExit() { self.AfterBuild(); }
		} encodeOnExit{ *this };
		const auto* sceneGraph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
		const auto* cam = sceneGraph ? At<const std::byte*>(sceneGraph, 0x128) : nullptr;
		const auto* sceneNode = Global<const std::byte*>(Engine::Address::kShadowSceneNode);
		const void* graph = sceneNode ? At<const void*>(sceneNode, kSceneNodeGraph) : nullptr;
		frame.graph = graph;
		NoteTimeline(graph, graph && graph != edgeGraph, false);
		if (!cam || !graph) {
			return;
		}
		const bool newGraph = graph != edgeGraph;
		if (newGraph) {
			edgeFlags.clear();
			edgeGraph = graph;
		}
		// Read before the lists, so a write during this walk is read by the next.
		const std::uint64_t listWrites = graphListWrites.load(std::memory_order_acquire);
		const bool listsWritten = newGraph || !roomIndex || listWrites != graphListsRead;
		graphListsRead = listWrites;
		bool roomsChanged = false;
		{
			// Encode numbers the programs by the graph's room order now, and ProgramOf answers from roomIndex, so the two must come from
			// the same list. A cell attach or detach adds and removes rooms without a new graph: rebuild whenever the list changes.
			const auto* graphRooms = At<const void* const*>(graph, kGraphRooms);
			const std::uint32_t count = graphRooms ? At<std::uint32_t>(graph, kGraphRoomCount) : 0;
			const auto same = [&] { return roomList.size() == count && (count == 0 || std::equal(roomList.begin(), roomList.end(), graphRooms)); };
			if (newGraph || !roomIndex || (listsWritten && !same())) {
				roomsChanged = true;
				if (!newGraph && roomIndex) {
					// The old list's rooms that left it or now sit at another index: their roots were culled through another room's program.
					std::uint32_t moved = 0, removed = 0;
					for (std::size_t i = 0; i < roomList.size(); ++i) {
						if (!roomList[i])
							continue;
						const auto* end = graphRooms + count;
						const auto* it = graphRooms ? std::find(graphRooms, end, roomList[i]) : end;
						if (it == end)
							++removed;
						else if (static_cast<std::size_t>(it - graphRooms) != i)
							++moved;
					}
					static std::uint32_t changes = 0;  // render thread
					if (++changes <= 16 || moved || removed)
						logger::info("[DCLF] portals: graph {} rooms changed without a new graph ({} -> {}; {} moved, {} removed); room index rebuilt", graph,
							roomList.size(), count, moved, removed);
				}
				++graphVersion;
				// A new map: render sides may still read the last one through their tickets' contexts.
				auto rooms = std::make_shared<Portals::RoomIndex>();
				for (std::uint32_t i = 0; i < count; ++i)
					if (graphRooms[i])
						rooms->emplace(graphRooms[i], i);
				roomIndex = std::move(rooms);
				roomList.assign(graphRooms, graphRooms + count);
			}
		}
		IndexGraph(graph, roomsChanged, listsWritten);
		if (roomsChanged && !newGraph)
			NoteTimeline(graph, false, true);
		frame.roomKeys.clear();
		frame.rooms.clear();
		frame.accumulated.clear();
		frame.cameraRoom = nullptr;
		dump.active = DumpWanted();
		{
			// Before the walk, which writes the edge flags the copy starts from.
			LARGE_INTEGER copyStart{}, copyEnd{};
			QueryPerformanceCounter(&copyStart);
			std::vector<Portals::GraphCopy::Shared> shared;
			shared.reserve(sharedNodes.size());
			for (const auto& node : sharedNodes)
				shared.push_back({ node.node, node.rooms });
			graphCopy = Portals::GraphCopy::Take(graph, graphVersion, roomList, shared, edgeFlags);
			QueryPerformanceCounter(&copyEnd);
			static const double msPerTick = Reports::MsPerTick();
			copyMs = static_cast<double>(copyEnd.QuadPart - copyStart.QuadPart) * msPerTick;
		}
		crossed.clear();
		states.clear();  // FUN_1401a4a00, before the walk
		boxes.clear();
		const auto nearPoint = SetCamera(cam);
		if (dump.active)
			DumpHeader(nearPoint, At<float>(cam, kCameraFrustum + 0x10));
		WalkFrom(graph, nearPoint);
		frame.valid = true;
	}

	RE::NiPoint3 PortalViews::SetCamera(const std::byte* a_camera)
	{
		// The process's planes (NiCullingProcess::SetFrustum through the camera) and FUN_140e16f70's camera-relative copy.
		camera.camera = a_camera;
		const auto& world = *reinterpret_cast<const RE::NiTransform*>(a_camera + kCameraRotation);
		const auto& frustum = *reinterpret_cast<const RE::NiFrustum*>(a_camera + kCameraFrustum);
		camera.eye = { world.translate.x, world.translate.y, world.translate.z };
		ShadowCameras::Planes planes;
		ShadowCameras::FrustumPlanes(frustum, world, planes);
		camera.view = {};
		for (std::uint32_t p = 0; p < 6; ++p)
			camera.view.plane[p] = planes.plane[p];
		camera.view.mask = planes.mask;
		camera.relative = camera.view;
		const auto& e = camera.eye;
		for (std::uint32_t p = 0; p < 2; ++p)
			if ((camera.view.mask >> p) & 1) {
				const auto& n = camera.view.plane[p];
				camera.relative.plane[p][3] = n[3] - ((e.y * n[1] + n[0] * e.x) + e.z * n[2]);
			}
		for (std::uint32_t p = 2; p < 6; ++p)
			camera.relative.plane[p][3] = 0.0f;
		const auto& r = world.rotate.entry;
		return { frustum.fNear * r[0][0] + e.x, frustum.fNear * r[1][0] + e.y, frustum.fNear * r[2][0] + e.z };
	}

	std::unique_ptr<PortalViews> PortalViews::Walker()
	{
		return std::unique_ptr<PortalViews>(new PortalViews());
	}

	bool PortalViews::WalkCopy(const Portals::Context& a_context, const std::byte* a_camera, std::vector<std::uint32_t>& a_words)
	{
		DCLF_ZONE("CS.DCLF.PortalViews.WalkCopy");
		const auto* graphCopyIn = a_context.graph.get();
		if (!graphCopyIn || !graphCopyIn->graph || !a_context.sharedPrograms)
			return false;
		copy = graphCopyIn;
		struct ClearCopy
		{
			PortalViews& self;
			~ClearCopy() { self.copy = nullptr; }
		} clearCopy{ *this };
		// The numbering the context's rooms and shared nodes carry, from the same Build as the copy.
		roomList = graphCopyIn->rooms;
		sharedNodes.clear();
		for (const auto& node : graphCopyIn->shared)
			sharedNodes.push_back({ node.node, node.rooms });
		sharedPrograms = a_context.sharedPrograms;
		roomIndex = a_context.rooms;
		edgeFlags.clear();
		for (const auto& [shape, flags] : graphCopyIn->edgeFlags)
			edgeFlags.emplace(shape, flags);
		edgeGraph = graphCopyIn->graph;
		frame.graph = graphCopyIn->graph;
		frame.sceneFrame = a_context.frame;
		frame.valid = false;
		frame.roomKeys.clear();
		frame.rooms.clear();
		frame.accumulated.clear();
		frame.cameraRoom = nullptr;
		crossed.clear();
		states.clear();
		boxes.clear();
		std::memcpy(walkCamera.data(), a_camera, walkCamera.size());
		const auto nearPoint = SetCamera(walkCamera.data());
		WalkFrom(graphCopyIn->graph, nearPoint);
		frame.valid = true;
		Encode(a_words, true, camera.view);
		return true;
	}

	bool PortalViews::IsPortal(const void* a_plane) const
	{
		return copy ? copy->IsPortal(a_plane) : RttiIs(a_plane, "BSPortal");
	}

	bool PortalViews::RoomHolds(const void* a_room, const RE::NiPoint3& a_point) const
	{
		if (!copy)
			return CallVirtual<bool>(a_room, 0x3F, &a_point);
		const float point[3]{ a_point.x, a_point.y, a_point.z };
		return copy->RoomHolds(a_room, point);
	}

	bool PortalViews::ShapeWithin(const void* a_shape, const PlaneSet& a_set, bool a_completely) const
	{
		if (!copy)
			return CallVirtual<bool>(a_shape, a_completely ? 0x2A : 0x29, &a_set);
		const auto kind = copy->BoundOf(a_shape);
		const auto* bytes = copy->Bytes(a_shape);
		return a_completely ? PortalShapes::Ports::CompletelyWithin(kind, bytes, a_set) : PortalShapes::Ports::Within(kind, bytes, a_set);
	}

	bool PortalViews::ShapeContains(const void* a_shape, const RE::NiPoint3& a_point) const
	{
		if (!copy)
			return CallVirtual<bool>(a_shape, 0x2C, &a_point);
		const float point[3]{ a_point.x, a_point.y, a_point.z };
		return PortalShapes::Ports::Contains(copy->BoundOf(a_shape), copy->Bytes(a_shape), point);
	}

	bool PortalViews::ParityWanted()
	{
		static const bool wanted = RegisteredSwitchValue("CS_DCLF_PORTAL_PARITY") == "1";
		return wanted;
	}

	void PortalViews::CheckCopyParity(const Portals::Context& a_context)
	{
		// The copy walk at the game camera must give the engine walk's words: the same graph, flags and camera, through the ports.
		if (!ParityWanted() || !a_context.graph || !camera.camera)
			return;
		DCLF_ZONE("CS.DCLF.PortalViews.Parity");
		static std::unique_ptr<PortalViews> walker = Walker();  // game thread
		static std::vector<std::uint32_t> words;
		static std::uint64_t checks = 0, differs = 0;
		static float worstMatrix = 0.0f;
		static Reports::Window window;
		if (!walker->WalkCopy(a_context, camera.camera, words))
			return;
		++checks;
		{
			// The render walk builds its camera's worldToCam (FrameCamera::UpdateWorldToCam): against the game camera's own, relative.
			::Snapshot::CameraView view;
			const auto& world = *reinterpret_cast<const RE::NiTransform*>(camera.camera + kCameraRotation);
			view.rotation = world.rotate;
			view.position = world.translate;
			view.frustum = *reinterpret_cast<const RE::NiFrustum*>(camera.camera + kCameraFrustum);
			::Snapshot::FrameCamera::UpdateWorldToCam(view);
			const float* engine = &At<float>(camera.camera, kCameraWorldToCam);
			for (std::uint32_t i = 0; i < 16; ++i) {
				const float a = engine[i], b = (&view.worldToCam[0][0])[i];
				worstMatrix = std::max(worstMatrix, std::abs(a - b) / std::max(1.0f, std::abs(a)));
			}
		}
		const bool same = words == a_context.programs;
		if (!same) {
			std::size_t at = 0;
			while (at < words.size() && at < a_context.programs.size() && words[at] == a_context.programs[at])
				++at;
			if (std::has_single_bit(++differs))
				logger::warn(
					"[DCLF] portal copy parity: scene frame {}: the copy walk's words differ from the engine walk's at word {} ({} words against {}); "
					"rooms {} against {}. Occurrences: {}",
					a_context.frame, at, words.size(), a_context.programs.size(), walker->frame.roomKeys.size(), frame.roomKeys.size(), differs);
		}
		if (window.Tick()) {
			logger::info("[DCLF] portal copy parity: {} checks, {} differ; copy misses {}; worldToCam rebuilt from the camera differs by {:.2e} at most (relative)",
				checks, differs, Portals::GraphCopy::Misses(), worstMatrix);
			checks = differs = 0;
			worstMatrix = 0.0f;
		}
	}

	void PortalViews::WalkFrom(const void* a_graph, const RE::NiPoint3& a_nearPoint)
	{
		// Judge the graph's planes before the walk, as the actor culler does (FUN_1414a8ba0). A linked pair needs its neighbour accepted.
		Each(a_graph, kGraphOccluders, [&](const void* a_occluder) {
			if (a_occluder && Plane(a_occluder))
				states[a_occluder] = PlaneJudged(a_occluder) ? 1 : 2;
		});
		const auto* graph = Obj(a_graph);
		const auto* roomArray = At<const void* const*>(graph, kGraphRooms);
		const std::uint32_t roomCount = roomArray ? At<std::uint32_t>(graph, kGraphRoomCount) : 0;
		const auto* rooms = roomArray ? reinterpret_cast<const void* const*>(Obj(roomArray)) : nullptr;
		if (dump.active) {
			dump.startStates = states;
			for (std::uint32_t i = 0; i < roomCount; ++i)
				if (rooms[i] && RoomHolds(rooms[i], a_nearPoint))
					dump.startRooms.push_back(rooms[i]);
			for (const void* room : dump.startRooms)
				Note("  near point in {} {} '{}'", RoomLabel(room), room, static_cast<const RE::NiAVObject*>(room)->name.c_str() ? static_cast<const RE::NiAVObject*>(room)->name.c_str() : "");  // lifetime-ok: a room from the graph's room list this walk, which just answered QPointWithin
			if (dump.startRooms.empty())
				Note("  near point in no room: one walk from unbound space");
		}
		const void* first = nullptr;
		bool isFirst = true;
		for (std::uint32_t i = 0; i < roomCount; ++i) {
			const void* room = rooms[i];
			// BSMultiBoundRoom::QPointWithin (vfunc 0x3F): its multibound or a joined one holds the point.
			if (room && RoomHolds(room, a_nearPoint)) {
				Walk(a_graph, room, isFirst);
				if (!first) {
					first = room;
					isFirst = false;
				}
			}
		}
		if (!first)
			Walk(a_graph, nullptr, true);
		frame.cameraRoom = first;
		// CalculateAndDrawShadowCasterLights finalizes unbound space's before the lists take their copies.
		Finalize(frame.unbound);
		BuildShared();
	}

	bool PortalViews::ParabolicVisible(const Parabolic& a_parabolic, const void* a_portal)
	{
		// TestBaseVisibility2 (0x14151a120) uses the portal's sphere. Outside the light's sphere culls. With +0x30200 set, the light's
		// second hemisphere, every sphere inside is seen.
		const float cx = At<float>(a_portal, kShapeCentre), cy = At<float>(a_portal, kShapeCentre + 4), cz = At<float>(a_portal, kShapeCentre + 8);
		const float hx = At<float>(a_portal, kShapeHalfX), hy = At<float>(a_portal, kShapeHalfY);
		const float r = hx > hy ? hx : hy;
		const float dx = cx - a_parabolic.centre.x, dy = cy - a_parabolic.centre.y, dz = cz - a_parabolic.centre.z;
		const float outside = (std::sqrt((dy * dy + dx * dx) + dz * dz) - r) - a_parabolic.radius;
		if (outside >= 0.0f)
			return false;
		const auto& n = a_parabolic.plane;
		const float side = ((cy * n[1] + cx * n[0]) + cz * n[2]) - n[3];
		if (!(side - r >= 0.0f) || a_parabolic.bothSides)
			return true;
		return side > 0.0f;
	}

	void PortalViews::WalkLight(const void* a_light, LightRooms& a_rooms)
	{
		// FUN_1414a2530 for a shadow light (vfunc 0x18 true).
		const auto* sceneNode = Global<const std::byte*>(Engine::Address::kShadowSceneNode);
		const void* graph = sceneNode ? At<const void*>(sceneNode, kSceneNodeGraph) : nullptr;
		const std::uint32_t roomCount = graph ? At<std::uint32_t>(graph, kGraphRoomCount) : 0;
		const auto* niLight = At<const std::byte*>(a_light, 0x48);
		a_rooms.walk = kLightUntouched;
		a_rooms.context.reset();
		lightFlagsPending = false;
		if (!roomCount) {
			a_rooms.walk = kLightNoGraph;
			return;
		}
		if (!niLight)
			return;
		// FUN_141509a00 (hidden, or faded under 0.05) and FUN_141509520 (on an object node) walk nothing.
		if ((At<std::uint32_t>(niLight, 0xF4) & 1) || 0.05f > At<float>(niLight, 0x134) || At<const void*>(a_light, 0x130))
			return;
		const auto* rooms = At<const void* const*>(graph, kGraphRooms);
		const auto& world = *reinterpret_cast<const RE::NiTransform*>(niLight + kCameraRotation);
		const Vec3 position{ world.translate.x, world.translate.y, world.translate.z };
		const float radius = At<float>(niLight, 0x128);
		a_rooms.rooms.clear();
		if (!At<std::uint8_t>(a_light, 0x47)) {
			// Not portal-strict: unbound space, and every room whose bound meets the light's sphere (FUN_141509080, FUN_140e14120).
			a_rooms.visibleUnbound = true;
			const RE::NiBound bound{ { position.x, position.y, position.z }, radius };
			for (std::uint32_t i = 0; i < roomCount; ++i)
				if (const void* room = rooms[i];
					room && CallVirtual<std::uint32_t>(room, 0x41, &bound) != 0 && std::find(a_rooms.rooms.begin(), a_rooms.rooms.end(), room) == a_rooms.rooms.end())
					a_rooms.rooms.push_back(room);
			a_rooms.walk = kLightBounds;
			return;
		}
		// The light's room process camera (+0x128 -> +0x18). Before the engine has made one, use what FUN_1414a6400 would, the NiCamera
		// constructor's (FUN_140d2afa0, then FUN_140d2c910 at identity).
		{
			auto* bytes = lightCamera.data();
			const auto* roomProcess = At<const std::byte*>(a_light, 0x128);
			const auto* processCamera = roomProcess ? At<const std::byte*>(roomProcess, 0x18) : nullptr;
			if (processCamera) {
				std::memcpy(bytes + kCameraWorldToCam, processCamera + kCameraWorldToCam, 0x40);
				std::memcpy(bytes + kCameraFrustum, processCamera + kCameraFrustum, 0x1C);
				std::memcpy(bytes + kCameraViewport, processCamera + kCameraViewport, 0x10);
			} else {
				std::memcpy(bytes + kCameraWorldToCam, kLightWorldToCam, sizeof(kLightWorldToCam));
				std::memcpy(bytes + kCameraFrustum, kLightFrustum, sizeof(kLightFrustum));
				bytes[kCameraFrustum + 0x18] = std::byte{ 0 };
				std::memcpy(bytes + kCameraViewport, kLightViewport, sizeof(kLightViewport));
			}
			std::memcpy(bytes + kCameraRotation, &world.rotate, sizeof(world.rotate));
			std::memcpy(bytes + kCameraEye, &world.translate, sizeof(world.translate));
		}
		const auto& r = world.rotate.entry;
		// FUN_141519d20: the plane through the light along its camera's forward (the rotation's first column).
		const auto* lightProcess = At<const std::byte*>(a_light, 0x128);
		const Parabolic sphere{ position, radius, { r[0][0], r[1][0], r[2][0], (position.y * r[1][0] + r[0][0] * position.x) + position.z * r[2][0] },
			lightProcess && At<std::uint64_t>(lightProcess, 0x30200) != 0 };
		// Swap in the light's frame, camera, crossed portals and a copy of the edge flags. The engine's flags live on shared shapes, so
		// CommitLightWalk keeps the copy only for a kept light. The box frustum and occluder states stay the main camera's.
		Camera light = camera;
		light.camera = lightCamera.data();
		light.eye = position;
		light.view = {};
		light.view.mask = 0;
		std::swap(camera, light);
		std::swap(frame, lightFrame);
		std::swap(crossed, lightCrossed);
		lightEdgeFlags = edgeFlags;
		std::swap(edgeFlags, lightEdgeFlags);
		parabolic = &sphere;
		frame.graph = graph;
		frame.valid = true;
		frame.sceneFrame = Scene::FrameView::Get().SceneStep();
		frame.roomKeys.clear();
		frame.rooms.clear();
		frame.accumulated.clear();
		frame.visibleUnbound = false;
		crossed.clear();
		const float nearDistance = At<float>(lightCamera.data(), kCameraFrustum + 0x10);
		const RE::NiPoint3 nearPoint{ nearDistance * r[0][0] + position.x, nearDistance * r[1][0] + position.y, nearDistance * r[2][0] + position.z };
		bool any = false;
		for (std::uint32_t i = 0; i < roomCount; ++i)
			if (const void* room = rooms[i]; room && CallVirtual<bool>(room, 0x3F, &nearPoint)) {
				Walk(graph, room, true);
				any = true;
			}
		if (!any)
			Walk(graph, nullptr, true);
		a_rooms.visibleUnbound = frame.visibleUnbound;
		a_rooms.rooms = frame.accumulated;
		a_rooms.walk = kLightWalked;
		// Snapshot while the light's scratch is active. lightFrame's vectors are reused and must never reach a consumer.
		auto context = std::make_shared<Portals::Context>();
		context->kind = Portals::Context::Kind::PointLight;
		context->frame = frame.sceneFrame;
		context->generation = ++contextGeneration;
		context->roomsGeneration = graphVersion;
		context->walkSphere = { position.x, position.y, position.z, radius };
		context->walkPlane = sphere.plane;
		context->bothSides = sphere.bothSides;
		context->strict = true;
		Encode(context->programs, false, camera.view);
		context->sharedNodes.assign(crossed.begin(), crossed.end());
		// A strict point process starts in mode 4, not the main list process's mode 0.
		if (context->programs[kPortalSetBytes / 4])
			context->programs[kPortalHeaderBytes / 4 + 6] = 4;
		a_rooms.context = std::move(context);
		lightFlagsPending = true;
		parabolic = nullptr;
		std::swap(edgeFlags, lightEdgeFlags);
		std::swap(crossed, lightCrossed);
		std::swap(frame, lightFrame);
		std::swap(camera, light);
	}

	void PortalViews::StampMainStep(std::uint32_t a_step)
	{
		frame.sceneFrame = a_step;
		// Contexts are immutable once made, so the stamped one is a copy.
		if (mainContext && mainContext->frame != a_step) {
			auto stamped = std::make_shared<Portals::Context>(*mainContext);
			stamped->frame = a_step;
			mainContext = std::move(stamped);
		}
	}

	void PortalViews::CommitLightWalk()
	{
		if (std::exchange(lightFlagsPending, false))
			edgeFlags = std::move(lightEdgeFlags);
	}

	bool PortalViews::SharesRoom(const LightRooms& a_light) const
	{
		if (a_light.visibleUnbound && frame.visibleUnbound)
			return true;
		for (const void* room : a_light.rooms)
			if (std::find(frame.accumulated.begin(), frame.accumulated.end(), room) != frame.accumulated.end())
				return true;
		return false;
	}

	void PortalViews::Encode(std::vector<std::uint32_t>& a_words, bool a_main, const PlaneSet& a_header) const
	{
		const auto* graph = frame.valid ? frame.graph : nullptr;
		const auto* roomArray = graph ? At<const void* const*>(Obj(graph), kGraphRooms) : nullptr;
		const std::uint32_t roomCount = roomArray ? At<std::uint32_t>(Obj(graph), kGraphRoomCount) : 0;
		const auto* graphRooms = roomArray ? reinterpret_cast<const void* const*>(Obj(roomArray)) : nullptr;
		// The main walk's extra programs follow the rooms', numbered as IndexGraph numbered them from the same room list.
		const bool extras = graph && a_main && roomCount == roomList.size() && frame.shared.size() == sharedNodes.size();
		const std::uint32_t sharedCount = extras ? static_cast<std::uint32_t>(sharedNodes.size()) : 0u;
		const std::uint32_t count = graph ? 1 + roomCount + (extras ? sharedCount + 1 : 0u) : 0;
		// Unbound space, then each room with its own cull mode, which BSMultiBoundRoom::OnVisible gives its children's process.
		std::vector<PortalModel::EncodeEntry> entries(count);
		for (std::uint32_t p = 0; p < 1 + roomCount && p < count; ++p) {
			const void* room = p ? graphRooms[p - 1] : nullptr;
			entries[p].program = p ? (room ? RoomProgram(room) : nullptr) : &frame.unbound;
			entries[p].cullMode = room ? static_cast<std::uint32_t>(reinterpret_cast<const RE::BSMultiBoundNode*>(Obj(room))->GetRuntimeData().cullingMode) : 0u;
			entries[p].room = p != 0;
		}
		if (extras) {
			// Each shared node's frustum, when a popped room has its portal. BSPortalSharedNode::OnVisible leaves the process's cull mode.
			for (std::uint32_t k = 0; k < sharedCount; ++k)
				entries[1 + roomCount + k].program = frame.sharedReached[k] ? &frame.shared[k] : nullptr;
			// The always-render children: ShadowSceneNode::OnVisible culls them last, with the list process's frustum cleared once it has
			// gone through a popped room (0x1414a0629, 0x1414a0760), else with unbound space's still in place.
			static const Program kViewOnly{};
			auto& last = entries[count - 1];
			last.program = frame.accumulated.empty() ? &frame.unbound : &kViewOnly;
		}
		// Encode runs from Build's exit guard and inside the light walk's swapped state, so it must not throw.
		PortalModel::Encode(a_header, entries, a_words, [](const PortalModel::EncodeError& a_error) {
			static std::uint64_t rejected = 0;  // render thread
			if (std::has_single_bit(++rejected))
				logger::error("[DCLF][structural-gap] portal program {} not lowered ({}); accepting its bounds. Occurrences: {}", a_error.program, a_error.what, rejected);
		});
	}

	int PortalViews::Visible(std::span<const std::uint32_t> a_words, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags,
		std::string& a_why)
	{
		using PortalModel::Reason;
		const auto verdict = PortalModel::Visible(a_words, a_program, a_centre, a_radius, a_nodeFlags);
		switch (verdict.reason) {
		case Reason::kNoProgram:
			a_why = "no program";
			break;
		case Reason::kZeroRadius:
			a_why = "zero radius";
			break;
		case Reason::kNotReached:
			a_why = fmt::format("program {} not reached", a_program);
			break;
		case Reason::kCullMode2:
			a_why = "cull mode 2";
			break;
		case Reason::kAlways:
			a_why = "always";
			break;
		case Reason::kPreprocessed:
			a_why = "preprocessed";
			break;
		case Reason::kViewPlane:
			a_why = fmt::format("view plane {}", verdict.detail);
			break;
		case Reason::kView:
			a_why = "view";
			break;
		case Reason::kAccepted:
			a_why = fmt::format("program {} accepted at op {}", a_program, verdict.detail);
			break;
		case Reason::kRejected:
			a_why = fmt::format("program {} rejected at op {}", a_program, verdict.detail);
			break;
		}
		return verdict.visible;
	}

	void PortalViews::NoteWalkRead() const
	{
		const auto walker = walkThread.load(std::memory_order_relaxed);
		if (walker == std::thread::id{} || walker == std::this_thread::get_id())
			return;
		static std::atomic<bool> logged{ false };
		if (!logged.exchange(true, std::memory_order_relaxed))
			logger::error(
				"[DCLF] portals: PortalViews::MainContext read on another thread than its walk's, which rewrites it meanwhile; read the frame's "
				"context (FrameContext) instead");
	}

	const Portals::Context* PortalViews::FrameContext() const
	{
		if (!Scene::FrameView::InGameHalf() && ::FrameAnchors::IsRenderOwner())
			return static_cast<const Portals::Context*>(TicketPartOf(TicketPart::Portals));
		return mainContext.get();
	}

	std::span<const std::uint32_t> PortalViews::FramePrograms() const
	{
		const auto* context = FrameContext();
		return context ? std::span<const std::uint32_t>(context->programs) : std::span<const std::uint32_t>();
	}

	std::uint64_t PortalViews::ProgramsVersion() const
	{
		const auto* context = FrameContext();
		return (ScenePublish::GatesVersion() + dumps.load(std::memory_order_relaxed)) * 0x9E3779B97F4A7C15ull ^ (context ? context->roomsGeneration : 0u);
	}

	std::uint32_t PortalViews::ProgramOf(const void* a_node) const
	{
		const auto* context = FrameContext();
		const auto* rooms = context ? context->rooms.get() : nullptr;
		if (!rooms)
			return kPortalNoProgram;
		// The node's chain from the scene family's records (Portals::GateFactsOf). A miss is counted and judges nothing: no program.
		thread_local ScenePublish::GateFacts facts;
		if (!Portals::GateFactsOf(a_node, facts) || facts.chain.empty())
			return kPortalNoProgram;
		// The nearest room or portal shared node decides: each installs its own frustum for its children.
		const auto* shared = context->sharedPrograms.get();
		for (const void* node : facts.chain) {
			if (const auto it = rooms->find(node); it != rooms->end())
				return 1 + it->second;
			if (shared)
				if (const auto it = shared->find(node); it != shared->end())
					return it->second;
		}
		if (context->alwaysRender && context->alwaysRender->contains(facts.chain.back()))
			return context->alwaysRenderProgram;
		return 0;
	}

	void PortalViews::ProgramsOf(std::span<const void* const> a_nodes, std::span<std::uint32_t> a_out) const
	{
		const auto* context = FrameContext();
		if (!context || !context->rooms) {
			std::fill(a_out.begin(), a_out.end(), kPortalNoProgram);
			return;
		}
		// The nearest room or portal shared node decides, as in ProgramOf.
		const auto test = [](const void* a_context, const void* a_node) -> std::uint32_t {
			const auto& c = *static_cast<const Portals::Context*>(a_context);
			if (const auto it = c.rooms->find(a_node); it != c.rooms->end())
				return 1 + it->second;
			if (c.sharedPrograms)
				if (const auto it = c.sharedPrograms->find(a_node); it != c.sharedPrograms->end())
					return it->second;
			return ScenePublish::kNoGateHit;
		};
		thread_local std::vector<ScenePublish::NearestGate> answers;
		answers.resize(a_nodes.size());
		ScenePublish::NearestGatesOf(a_nodes, test, context, answers);
		for (std::size_t i = 0; i < a_nodes.size(); ++i) {
			const auto& answer = answers[i];
			using ScenePublish::ChainState;
			if (answer.state == ChainState::Unknown && a_nodes[i]) {
				// ProgramOf's path counts and names the miss.
				a_out[i] = ProgramOf(a_nodes[i]);
				continue;
			}
			if (answer.state != ChainState::Known && answer.state != ChainState::OutOfWorld)
				a_out[i] = kPortalNoProgram;
			else if (answer.hit != ScenePublish::kNoGateHit)
				a_out[i] = answer.hit;
			else
				a_out[i] = context->alwaysRender && context->alwaysRender->contains(answer.top) ? context->alwaysRenderProgram : 0;
		}
	}

	std::uint32_t PortalViews::ProgramOfRoom(const void* a_room) const
	{
		const auto* context = FrameContext();
		const auto* rooms = context ? context->rooms.get() : nullptr;
		if (!rooms)
			return kPortalNoProgram;
		const auto it = rooms->find(a_room);
		return it != rooms->end() ? 1 + it->second : kPortalNoProgram;
	}

	PortalViews::VisibleSet::Answer PortalViews::VisibleSet::Visible(const void* a_key, bool a_previous) const
	{
		// Main::IsRoomVisible (0x140649f20). True for no node, a non-room key or no entry. A shared node is held if its portal's
		// entrance or exit room is (+0x140 -> +0x118, +0x120).
		if (!a_key)
			return { true, kNoKey };
		if (!graph)
			return { true, kOther };
		const Keys& keys = a_previous ? previous : current;
		if (graph->rooms.contains(a_key))
			return { keys.rooms.contains(a_key), kRoom };
		const auto it = graph->shared.find(a_key);
		if (it == graph->shared.end())
			return { true, kOther };
		const auto& [a, b] = it->second;
		return { keys.shared.contains(a_key) || (a && keys.rooms.contains(a)) || (b && keys.rooms.contains(b)), kShared };
	}

	PortalViews::VisibleSetHold::VisibleSetHold()
	{
		// Count before the load, both seq_cst, so a publish that replaces this set sees the count.
		auto& self = PortalViews::Get();
		self.visibleReaders.fetch_add(1, std::memory_order_seq_cst);
		set = self.visibleSet.load(std::memory_order_seq_cst);
	}

	PortalViews::VisibleSetHold::~VisibleSetHold()
	{
		PortalViews::Get().visibleReaders.fetch_sub(1, std::memory_order_release);
	}

	void PortalViews::AfterBuild()
	{
		auto context = std::make_shared<Portals::Context>();
		Encode(context->programs, true, camera.view);
		context->graph = frame.valid ? graphCopy : nullptr;
		context->frame = frame.sceneFrame;
		context->generation = ++contextGeneration;
		context->roomsGeneration = graphVersion;
		context->rooms = roomIndex;
		context->sharedPrograms = sharedPrograms;
		context->alwaysRender = alwaysRender;
		context->alwaysRenderProgram = 1 + static_cast<std::uint32_t>(roomList.size() + sharedNodes.size());
		mainContext = std::move(context);
		if (frame.valid)
			CheckCopyParity(*mainContext);
		if (Features::Portals::History::Active())
			NoteHistory();
		if (dump.active) {
			DumpFinish();
			dump.active = false;
		}
		if (!publishVisible.load(std::memory_order_acquire))
			return;
		PublishVisible();
		if (visibleReports.Tick())
			Features::Portals::RoomVisibilityLines();
	}

	void PortalViews::WalkReport::Add(double a_ms, double a_copyMs, std::uint32_t a_rooms, std::uint32_t a_graphRooms, std::size_t a_words, const Portals::GraphCopy* a_copy)
	{
		++walks;
		sumMs += a_ms;
		maxMs = std::max(maxMs, a_ms);
		sumCopyMs += a_copyMs;
		maxCopyMs = std::max(maxCopyMs, a_copyMs);
		sumRooms += a_rooms;
		maxRooms = std::max(maxRooms, a_rooms);
		graphRooms = a_graphRooms;
		sumWords += a_words;
		if (a_copy) {
			copyObjects = a_copy->Objects();
			copyBytes = a_copy->Size();
		}
		if (!window.Tick())
			return;
		logger::info(
			"[DCLF] portal walk: {} builds of {} rooms: {:.3f} ms mean, {:.3f} ms max, of which the graph copy {:.3f} ms mean, {:.3f} ms max ({} objects, {} bytes); "
			"rooms reached {:.1f} mean, {} max; {:.0f} program words mean",
			walks, graphRooms, sumMs / walks, maxMs, sumCopyMs / walks, maxCopyMs, copyObjects, copyBytes, static_cast<double>(sumRooms) / walks, maxRooms,
			static_cast<double>(sumWords) / walks);
		*this = WalkReport{ .window = window };
	}

	void PortalViews::PublishVisible()
	{
		DCLF_ZONE("CS.DCLF.PortalViews.VisibleSet");
		// No walk this frame means no graph, so every key answers true.
		const void* graph = frame.valid ? frame.graph : nullptr;
		if (graph) {
			// A cell attach or detach changes the rooms and portals without a new graph.
			const auto* rooms = At<const void* const*>(graph, kGraphRooms);
			const std::uint32_t roomCount = rooms ? At<std::uint32_t>(graph, kGraphRoomCount) : 0;
			std::uint64_t signature = (static_cast<std::uint64_t>(roomCount) << 32) ^ ListCount(graph, kGraphPortals);
			for (std::uint32_t i = 0; i < roomCount; ++i)
				if (rooms[i])
					signature = signature * 0x100000001B3ull ^ ListCount(rooms[i], kRoomPortals);
			if (!graphKeys || graphKeys->graph != graph || graphKeys->signature != signature) {
				auto keys = std::make_shared<VisibleSet::GraphKeys>();
				keys->graph = graph;
				keys->signature = signature;
				const auto addPortal = [&](const void* a_portal) {
					if (const void* shared = a_portal ? At<const void*>(a_portal, kPortalShared) : nullptr)
						keys->shared.try_emplace(shared, std::array<const void*, 2>{ At<const void*>(a_portal, kPortalRoomA), At<const void*>(a_portal, kPortalRoomB) });
				};
				ForList(graph, kGraphPortals, addPortal);
				for (std::uint32_t i = 0; i < roomCount; ++i)
					if (rooms[i]) {
						keys->rooms.insert(rooms[i]);
						ForList(rooms[i], kRoomPortals, addPortal);
					}
				graphKeys = std::move(keys);
			}
		}
		auto set = std::make_shared<VisibleSet>();
		set->generation = visibleGeneration.load(std::memory_order_relaxed) + 1;
		set->sceneFrame = frame.sceneFrame;
		// After a cell change the engine's map may still hold the last graph's keys for one frame.
		const void* graphNow = graph ? graphKeys->graph : nullptr;
		const void* graphBefore = visibleOwned && visibleOwned->graph ? visibleOwned->graph->graph : nullptr;
		set->graphAge = visibleOwned && graphNow == graphBefore ? std::min(visibleOwned->graphAge + 1, 1000u) : 0u;
		if (visibleOwned)
			set->previous = visibleOwned->current;
		if (graph) {
			set->graph = graphKeys;
			// The walk's rooms and crossed portals' shared nodes, then every portal of each popped room, as DrawWorld_BuildSceneLists adds them.
			set->current.rooms.insert(frame.roomKeys.begin(), frame.roomKeys.end());
			set->current.shared.insert(crossed.begin(), crossed.end());
			for (const void* room : frame.accumulated)
				ForList(room, kRoomPortals, [&](const void* a_portal) {
					if (const void* shared = a_portal ? At<const void*>(a_portal, kPortalShared) : nullptr)
						set->current.shared.insert(shared);
				});
		}
		const std::uint64_t generation = set->generation;
		if (visibleOwned)
			visibleRetired.push_back(std::move(visibleOwned));
		visibleOwned = std::move(set);
		visibleSet.store(visibleOwned.get(), std::memory_order_seq_cst);
		visibleGeneration.store(generation, std::memory_order_release);
		// A reader counted here may hold any retired set. With none, nothing can.
		if (visibleReaders.load(std::memory_order_seq_cst) == 0)
			visibleRetired.clear();
	}
}
