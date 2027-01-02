// Each function names the engine function it ports (AE 1.6.1170). The arithmetic keeps the engine's grouping wherever it decides
// a comparison, so that the results can match the engine's to the last bit on AE.

#include "Features/DrawcallLimitFix/Features/Portals/PortalWalk.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/ShadowCameras.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>

namespace DCLF
{
	namespace
	{
		using namespace Engine;
		using namespace PortalShapes;

		/** @brief The box silhouette's ceiling: cvttss2si, then up by one unless exact or negative (INT_MIN saturates). */
		std::int32_t Ceil(float a_value)
		{
			std::int32_t t = std::isfinite(a_value) && std::abs(a_value) < 2147483520.0f ? static_cast<std::int32_t>(a_value) : std::numeric_limits<std::int32_t>::min();
			if (t != std::numeric_limits<std::int32_t>::min() && static_cast<float>(t) != a_value)
				t += std::signbit(a_value) ? 0 : 1;
			return t;
		}

		/**
		 * @brief Whether the edge from a to b shows in a_set, given the planes each end is outside of. With ends outside different planes, it shows
		 * when it crosses one of them at a point no other plane rejects.
		 */
		bool EdgeVisible(const PortalModel::PlaneSet& a_set, const V& a, const V& b, std::uint32_t a_outsideA, std::uint32_t a_outsideB)
		{
			if (a_outsideA & a_outsideB)
				return false;
			const std::uint32_t x = a_outsideA ^ a_outsideB;
			bool visible = x == 0;
			for (std::uint32_t p = 0; p < 6 && !visible; ++p) {
				if (!(((a_set.mask & x) >> p) & 1))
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
			return visible;
		}

		/** @brief Runs a program with a_test(token, set). One that reaches no verdict counts as visible, which draws more and hides nothing. */
		template <class F>
		bool RunProgram(const PortalModel::Program& a_program, F&& a_test)
		{
			std::uint32_t i = a_program.firstOp;
			for (std::uint32_t guard = 0; guard < 4096 && i < a_program.ops.size(); ++guard) {
				const std::uint32_t t = a_program.ops[i].word;
				if (t == kAccept || t == kReject)
					return t == kAccept;
				bool result = false;
				if (IsTest(t) && i + 1 < a_program.ops.size()) {
					const std::uint32_t s = a_program.ops[i + 1].word;
					result = a_test(t, s < a_program.sets.size() ? a_program.sets[s] : PortalModel::PlaneSet{});
				}
				i = result ? a_program.ops[i].yes : a_program.ops[i].no;
			}
			return true;
		}

		/** @brief AE 76219 / AE 76226: a quickhull of eight integer points, evaluated in float. */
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

		// The box's faces, in the engine's order: two triangles each; the plane is the first three, the quad (t0, t1, t2, t5).
		constexpr std::array<std::array<std::uint32_t, 6>, 6> kBoxFaces{ { { 0, 1, 2, 0, 2, 3 }, { 5, 1, 0, 5, 0, 4 }, { 3, 2, 6, 3, 6, 7 }, { 6, 5, 4, 4, 6, 7 },
			{ 0, 3, 7, 0, 7, 4 }, { 2, 1, 5, 2, 5, 6 } } };

		/** @brief Whether no edge of a portal was clipped. */
		bool Unclipped(const std::array<std::uint8_t, 4>& a_flags) { return a_flags == std::array<std::uint8_t, 4>{}; }
	}

	const PortalWalk::Program* PortalWalk::RoomProgram(const void* a_room) const
	{
		const auto index = FindRoom(a_room);
		return index >= 0 ? &frame.rooms[index] : nullptr;
	}

	std::int32_t PortalWalk::FindRoom(const void* a_room) const
	{
		// Match the visibility map, which returns the first entry inserted under a key.
		for (std::size_t i = 0; i < frame.roomKeys.size(); ++i)
			if (frame.roomKeys[i] == a_room)
				return static_cast<std::int32_t>(i);
		return -1;
	}

	std::uint32_t PortalWalk::AddRoom(const void* a_room)
	{
		frame.roomKeys.push_back(a_room);
		frame.rooms.emplace_back();
		return static_cast<std::uint32_t>(frame.rooms.size() - 1);
	}

	void PortalWalk::BuildShared(const Portals::RoomIndex& a_programs)
	{
		// DrawWorld_BuildSceneLists (AE 36643+0x7c0) and ShadowSceneNode::OnVisible (AE 106322+0x210) go through every portal of each popped
		// room and build a shared node's frustum the first time it comes up (AE 106379). BSPortalSharedNode::OnVisible (AE 76448) culls the
		// node's children through it. Without a popped room's portal they are never culled into, so not drawn.
		frame.shared.resize(graph->shared.size());
		frame.sharedReached.assign(graph->shared.size(), 0);
		const auto base = 1 + static_cast<std::uint32_t>(graph->rooms.size());
		const auto side = [&](const void* a_room) {
			return a_room ? PortalModel::SharedSide{ RoomProgram(a_room) } : PortalModel::SharedSide{ &frame.unbound, true, frame.visibleUnbound };
		};
		for (const void* room : frame.accumulated)
			Each(room, kRoomPortals, [&](const void* a_portal) {
				const auto* portal = a_portal ? Obj(a_portal) : nullptr;
				const void* node = portal ? At<const void*>(portal, kPortalShared) : nullptr;
				const auto it = node ? a_programs.find(node) : a_programs.end();
				if (it == a_programs.end() || it->second < base || it->second - base >= frame.shared.size())
					return;
				const std::uint32_t k = it->second - base;
				if (frame.sharedReached[k])
					return;
				frame.sharedReached[k] = 1;
				PortalModel::SharedFrustum(frame.shared[k], side(At<const void*>(portal, kPortalRoomA)), side(At<const void*>(portal, kPortalRoomB)),
					{ camera.eye.x, camera.eye.y, camera.eye.z });
			});
	}

	void PortalWalk::Reset(Program& a_program) const
	{
		PortalModel::Reset(a_program, { camera.eye.x, camera.eye.y, camera.eye.z });
	}

	void PortalWalk::CopyMasked(Program& a_out, const Program& a_parent, const void* a_portal)
	{
		// AE 76838: a set the portal lies wholly inside with no edge clipped is turned off for the child room.
		PortalModel::CopyMasked(a_out, a_parent, [&](const PlaneSet& a_set) {
			return PortalVsSetEdges(a_portal, a_set) && Unclipped(edgeFlags[a_portal]);
		});
	}

	PortalWalk::Quad PortalWalk::Corners(const void* a_object) const
	{
		// BSPortal::sub (AE 76426): A = hx * column 0, B = hy * column 2.
		const auto* a_quad = Obj(a_object);
		const float cx = At<float>(a_quad, kShapeCentre), cy = At<float>(a_quad, kShapeCentre + 4), cz = At<float>(a_quad, kShapeCentre + 8);
		const float hx = At<float>(a_quad, kShapeHalfX), hy = At<float>(a_quad, kShapeHalfY);
		const float ax = hx * M(a_quad, 0, 0), ay = hx * M(a_quad, 1, 0), az = hx * M(a_quad, 2, 0);
		const float bx = hy * M(a_quad, 0, 2), by = hy * M(a_quad, 1, 2), bz = hy * M(a_quad, 2, 2);
		const float sx = bx + ax, sy = by + ay, sz = bz + az;
		const float dx = ax - bx, dy = ay - by, dz = az - bz;
		return { Vec3{ sx + cx, sy + cy, sz + cz }, Vec3{ dx + cx, dy + cy, dz + cz }, Vec3{ cx - sx, cy - sy, cz - sz }, Vec3{ cx - dx, cy - dy, cz - dz } };
	}

	PortalWalk::PlaneSet PortalWalk::PortalPlanes(const void* a_quad, const Vec3& a_eye)
	{
		// AE 76429: the quad's plane, then its four edges through the camera. Slot 1 is the zero plane, off, and clipped edges are off.
		const auto c = Corners(a_quad);
		PlaneSet out;
		out.mask = 0x3D;
		out.plane[0] = PlaneFromPoints(c[0], c[1], c[2]);
		// Seen from its front, the quad and its edges turn the other way.
		const bool front = !(Dist(out.plane[0], a_eye) <= 0.0f);
		if (front)
			out.plane[0] = PlaneFromPoints(c[1], c[0], c[2]);
		constexpr std::array<std::array<std::uint32_t, 2>, 4> kEdges{ { { 0, 1 }, { 2, 3 }, { 3, 0 }, { 1, 2 } } };
		const auto& f = edgeFlags[a_quad];
		for (std::uint32_t e = 0; e < 4; ++e) {
			const auto &a = c[kEdges[e][0]], &b = c[kEdges[e][1]];
			out.plane[2 + e] = front ? PlaneFromPoints(b, a, a_eye) : PlaneFromPoints(a, b, a_eye);
			if (f[e] == 1)
				out.mask &= ~(4u << e);
		}
		return out;
	}

	void PortalWalk::AddPortal(Program& a_program, const void* a_portal)
	{
		// AE 76829: all six planes on, or none within 5 units of the portal's plane.
		const auto c = Corners(a_portal);
		const std::uint32_t s = a_program.freePlane;
		Note("        portal {} added as set {}", a_portal, s);
		EmitTest(a_program, kPortalTest, s);
		const Vec3 eye{ a_program.eye[0], a_program.eye[1], a_program.eye[2] };
		auto& set = Grow(a_program, s);
		set = PortalPlanes(a_portal, eye);
		set.mask = std::abs(Dist(PlaneFromPoints(c[0], c[1], c[2]), eye)) <= 5.0f ? 0u : 0x3Fu;
		++a_program.freePlane;
	}

	void PortalWalk::AddPlane(Program& a_program, const void* a_plane)
	{
		// AE 76832: an occlusion plane, or with an accepted neighbour on the same side the linked pair.
		const void* links[4];
		for (std::size_t i = 0; i < 4; ++i)
			links[i] = At<const void*>(Obj(a_plane), kPlaneLinks[i]);
		const void* covering = links[0] ? links[0] : links[2];
		const void* neighbour = covering;
		if (!neighbour)
			neighbour = links[1] ? links[1] : links[3];
		const Vec3 eye{ a_program.eye[0], a_program.eye[1], a_program.eye[2] };
		const auto side = [&](const void* a_quad) {
			const auto c = Corners(a_quad);
			const float d = Dist(PlaneFromPoints(c[0], c[1], c[2]), eye);
			return (d > 0.0f) - (d < 0.0f);
		};
		const std::uint32_t s = a_program.freePlane;
		if (neighbour && states[neighbour] == 1 && side(a_plane) == side(neighbour)) {
			if (covering)
				return;
			Note("        occluder plane {} added with its neighbour {} as sets {} to {}", a_plane, neighbour, s, s + 3);
			Emit(a_program, kAnd);
			EmitTest(a_program, kOccluderTest, s);
			EmitTest(a_program, kOccluderTest, s + 1);
			Emit(a_program, kOr);
			EmitTest(a_program, kOccluderTest, s + 2);
			EmitTest(a_program, kOccluderTest, s + 3);
			Emit(a_program, kClose);
			Emit(a_program, kClose);
			Grow(a_program, s + 3);
			a_program.sets[s] = a_program.sets[s + 2] = PortalPlanes(a_plane, eye);
			a_program.sets[s + 2].mask &= ~(links[1] ? 0x04u : 0x08u);
			a_program.sets[s + 1] = a_program.sets[s + 3] = PortalPlanes(neighbour, eye);
			a_program.sets[s + 3].mask &= ~(links[1] ? 0x08u : 0x10u);
			a_program.freePlane += 4;
			return;
		}
		Note("        occluder plane {} added as set {}", a_plane, s);
		EmitTest(a_program, kOccluderTest, s);
		Grow(a_program, s) = PortalPlanes(a_plane, eye);
		++a_program.freePlane;
	}

	bool PortalWalk::AddBox(Program& a_program, const void* a_box)
	{
		// AE 76833: OR(not wholly inside set 0, not wholly inside set 1); both sets copied, counted only when the box is valid.
		auto& scratch = boxes[a_box];
		const bool ok = BoxSilhouette(a_box, scratch);
		const std::uint32_t s = a_program.freePlane;
		Grow(a_program, s + 1);
		a_program.sets[s] = scratch.set[0];
		a_program.sets[s + 1] = scratch.set[1];
		if (ok) {
			Note("        occluder box {} added as sets {} and {}", a_box, s, s + 1);
			Emit(a_program, kOr);
			EmitTest(a_program, kOccluderTest, s);
			EmitTest(a_program, kOccluderTest, s + 1);
			Emit(a_program, kClose);
			a_program.freePlane += 2;
		}
		return ok;
	}

	void PortalWalk::AddOccluderTop(Program& a_program, const void* a_occluder, bool& a_needOpen)
	{
		// AE 76831: an occluder of the start room's or unbound space's frustum, opening the AND on the first one used.
		auto& state = states[a_occluder];
		if (!graph->IsPlane(a_occluder)) {
			bool ok = false;
			const bool inView = state == 1 || (state == 0 && BoxInView(a_occluder));
			if (inView) {
				if (a_needOpen)
					Emit(a_program, kAnd);
				ok = AddBox(a_program, a_occluder);
				if (ok)
					a_needOpen = false;
				else if (a_needOpen)
					--a_program.freeOp;
			}
			states[a_occluder] = ok ? 1 : 2;
			return;
		}
		if (state == 2)
			return;
		// Not by WithinFrustumDistFirst, whose rectangle bug accepts planes wholly outside the view.
		if (state == 0 && !PlaneJudged(a_occluder))
			return;
		if (a_needOpen) {
			Emit(a_program, kAnd);
			a_needOpen = false;
		}
		AddPlane(a_program, a_occluder);
	}

	void PortalWalk::AddOccluderRoom(Program& a_program, const void* a_occluder, const Program* a_parent)
	{
		// AE 76830: an occluder of a room reached through a portal. Nothing in the walk accepts a plane, so only those accepted before it count.
		if (!graph->IsPlane(a_occluder)) {
			bool ok = false;
			if (!a_parent || TestShapeProgram(*a_parent, a_occluder))
				ok = AddBox(a_program, a_occluder);
			states[a_occluder] = ok ? 1 : 2;
			return;
		}
		if (states[a_occluder] == 1 && (!a_parent || TestQuadProgram(*a_parent, a_occluder)))
			AddPlane(a_program, a_occluder);
	}

	bool PortalWalk::QuadVsSet(const PlaneSet& a_set, const Quad& a_quad, Flags& a_flags)
	{
		// AE 76164: whether the quad meets the frustum, and which edges are clipped (written unless wholly outside a plane).
		std::array<std::uint32_t, 4> outside{};
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((a_set.mask >> p) & 1))
				continue;
			std::uint32_t count = 0;
			for (std::uint32_t j = 0; j < 4; ++j)
				if (Dist(a_set.plane[p], a_quad[j]) < 0.0f) {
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
			a_flags[e] = EdgeVisible(a_set, a, b, outside[kEdges[e][0]], outside[kEdges[e][1]]) ? 0 : 1;
		}
		if (a_flags[0] == 0 || a_flags[1] == 0 || a_flags[2] == 0 || a_flags[3] == 0)
			return true;
		// Every edge clipped: does the frustum's axis pierce the quad, or a diagonal cross a side plane inside the frustum?
		const auto& n0 = a_set.plane[0];
		const float p0x = n0[0] * n0[3], p0y = n0[1] * n0[3], p0z = n0[2] * n0[3];
		const float dirx = (p0x + n0[0]) - p0x, diry = (p0y + n0[1]) - p0y, dirz = (p0z + n0[2]) - p0z;
		const auto& q = a_quad;
		const auto normal = PlaneFromPoints(q[0], q[1], q[2]);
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
		// AE 76163 on the diagonals against the side planes.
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

	bool PortalWalk::AllCornersInside(const Quad& a_quad, const PlaneSet& a_set)
	{
		// AE 76435.
		for (std::uint32_t p = 0; p < 6; ++p)
			if ((a_set.mask >> p) & 1)
				for (const auto& c : a_quad)
					if (Dist(a_set.plane[p], c) < 0.0f)
						return false;
		return true;
	}

	bool PortalWalk::PortalVsSetEdges(const void* a_portal, const PlaneSet& a_set)
	{
		// AE 76434: false when the portal is wholly outside a plane; the edge flags from the corners' outside masks.
		const auto c = Corners(a_portal);
		std::array<std::uint32_t, 4> m{};
		bool result = true;
		for (std::uint32_t k = 0; k < 6; ++k) {
			if (!((a_set.mask >> k) & 1))
				continue;
			bool all = true;
			for (std::uint32_t j = 0; j < 4; ++j) {
				const bool out = Dist(a_set.plane[k], c[j]) < 0.0f;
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

	bool PortalWalk::WithinFrustumDistFirst(const void* a_quad, const PlaneSet& a_planes, const Vec3& a_eye)
	{
		// BSOcclusionPlane::WithinFrustumDistFirst (AE 76436). A camera within 5 units of a portal's plane and over it sees the portal.
		const auto c = Corners(a_quad);
		const auto p = PlaneFromPoints(c[0], c[1], c[2]);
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
		if (-5.0f <= s && s < 5.0f && inRect())
			return graph->IsPortal(a_quad);
		if (QuadVsSet(a_planes, c, edgeFlags[a_quad]))
			return true;
		return dN < ((n0[0] * px + n0[1] * py) + n0[2] * pz) - n0[3] && inRect();
	}

	bool PortalWalk::PlaneJudged(const void* a_plane)
	{
		// AE 106433, HighActorCuller::Operate's test, which judges every untested graph occluder before Main::Update's walk. It takes the
		// eye-relative corners (AE 76433), and a one-sided plane only with the eye behind it (AE 76438).
		const auto c = Corners(a_plane);
		const auto& e = camera.eye;
		Quad relative;
		for (std::size_t i = 0; i < 4; ++i)
			relative[i] = Sub(c[i], e);
		const bool inView = QuadVsSet(camera.relative, relative, edgeFlags[a_plane]);
		if (At<std::uint8_t>(Obj(a_plane), kPlaneTwoSided) != 0)
			return inView;
		return inView && Dist(PlaneFromPoints(c[0], c[1], c[2]), e) < 0.0f;
	}

	bool PortalWalk::TestQuadProgram(const Program& a_program, const void* a_quad)
	{
		// AE 76822: the program run on a quad (portal tests write its edge flags).
		if (a_program.freeOp == 0)
			return true;
		const auto corners = Corners(a_quad);
		return RunProgram(a_program, [&](std::uint32_t a_test, const PlaneSet& a_set) {
			return a_test == kPortalTest ? QuadVsSet(a_set, corners, edgeFlags[a_quad]) : !AllCornersInside(corners, a_set);
		});
	}

	bool PortalWalk::TestShapeProgram(const Program& a_program, const void* a_box) const
	{
		// AE 76823: the program run on a box's bound shape (its WithinFrustum, vfunc 0x29, and CompletelyWithinFrustum, 0x2A).
		const void* shape = At<const void*>(Obj(a_box), kBoxBound);
		if (a_program.freeOp == 0 || !shape)
			return true;
		return RunProgram(a_program, [&](std::uint32_t a_test, const PlaneSet& a_set) {
			return a_test == kPortalTest ? ShapeWithin(shape, a_set, false) : !ShapeWithin(shape, a_set, true);
		});
	}

	bool PortalWalk::BoxInView(const void* a_box) const
	{
		// AE 76410: false with the camera inside, wholly outside a view plane, or with no overlap on the box's axes.
		const auto* box = Obj(a_box);
		const void* shape = At<const void*>(box, kBoxBound);
		const float eye[3]{ camera.eye.x, camera.eye.y, camera.eye.z };
		if (shape && Ports::Contains(graph->BoundOf(shape), graph->Bytes(shape), eye))
			return false;
		const auto k = BoxCorners(box);
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!((camera.view.mask >> p) & 1))
				continue;
			bool all = true;
			for (const auto& c : k)
				all = all && Dist(camera.view.plane[p], c) < 0.0f;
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

	bool PortalWalk::BoxSilhouette(const void* a_box, BoxScratch& a_scratch)
	{
		// AE 76408: cached while the box's state is set this frame. Else the silhouette planes from the projected corners' hull.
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
		std::array<std::array<std::int32_t, 2>, 8> points{};
		const auto project = [&](std::uint32_t i, const V& p) {
			// AE 70639 (WorldPtToScreen): on failure x, y keep the last corner's.
			const float w = std::abs(((p.x * m[12] + p.y * m[13]) + p.z * m[14]) + m[15]);
			if (!(w <= 1e-5f)) {
				const float inverse = 1.0f / w;
				const float sx = (((p.y * m[1] + p.x * m[0]) + p.z * m[2]) + m[3]) * inverse;
				const float sy = (((m[5] * p.y + m[4] * p.x) + m[6] * p.z) + m[7]) * inverse;
				x = (vr - vl) * 0.5f * sx + (vr + vl) * 0.5f;
				y = (vt - vb) * 0.5f * sy + (vt + vb) * 0.5f;
			}
			points[i] = { Ceil(x * 1024.0f), Ceil(y * 1024.0f) };
		};
		float nearest = FLT_MAX;
		for (std::uint32_t i = 0; i < 8; ++i) {
			project(i, k[i]);
			const float d = (((k[i].y - camera.eye.y) * forward.y + (k[i].x - camera.eye.x) * forward.x) + (k[i].z - camera.eye.z) * forward.z) - nearDistance;
			nearest = std::min(d, nearest);
		}
		if (nearest < 0.0f) {
			const V offset = Scale(forward, nearest * 1.1f);
			for (std::uint32_t i = 0; i < 8; ++i)
				project(i, Sub(k[i], offset));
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
			put(PlaneFromPoints(a, e, b));
		}
		for (std::uint32_t f = 0; f < 6; ++f) {
			const auto& t = kBoxFaces[f];
			const auto plane = PlaneFromPoints(k[t[0]], k[t[1]], k[t[2]]);
			if (Dist(plane, camera.eye) > 0.0f) {
				a_scratch.face[f] = -1;
			} else {
				a_scratch.face[f] = static_cast<std::int32_t>((s << 8) | j);
				put(plane);
			}
		}
		return BoxRefine(a_box, a_scratch);
	}

	bool PortalWalk::BoxRefine(const void* a_box, BoxScratch& a_scratch) const
	{
		// AE 76413: the silhouette edges the camera-relative frustum clips taken off; valid when a back face meets it.
		const auto& g = camera.relative;
		const auto k = BoxCorners(Obj(a_box));
		std::array<V, 8> rel{};
		for (std::uint32_t i = 0; i < 8; ++i)
			rel[i] = Sub(k[i], camera.eye);
		const auto count = a_scratch.hullCount;
		std::array<std::uint32_t, 8> outside{};
		bool allOutside = false;
		for (std::uint32_t p = 0; p < 6 && !allOutside; ++p) {
			if (!((g.mask >> p) & 1))
				continue;
			bool all = true;
			for (std::uint32_t i = 0; i < count; ++i) {
				if (Dist(g.plane[p], rel[a_scratch.hull[i]]) < 0.0f)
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
				const bool visible = EdgeVisible(g, a, b, outside[i], outside[next]);
				set.mask = visible ? (set.mask | bit) : (set.mask & ~bit);
			}
		}
		bool valid = false;
		for (std::uint32_t f = 0; f < 6; ++f) {
			if (a_scratch.face[f] == -1)
				continue;
			const auto& t = kBoxFaces[f];
			const Quad quad{ rel[t[0]], rel[t[1]], rel[t[2]], rel[t[5]] };
			Flags scratch{};
			if (QuadVsSet(g, quad, scratch))
				valid = true;
		}
		return valid;
	}

	void PortalWalk::Walk(const void* a_startRoom, bool a_isFirst)
	{
		// AE 106378: a FIFO over the rooms from the start (or unbound space), each portal crossed once.
		if (a_isFirst)
			frame.visibleUnbound = false;
		if (notes)
			Note("walk from {}", SpaceName(a_startRoom));
		Reset(frame.unbound);
		const auto addOccluders = [&](Program& a_program, const void* a_owner, std::size_t a_head) {
			if (graph->List(a_owner, a_head).empty())
				return;
			bool needOpen = true;
			Each(a_owner, a_head, [&](const void* a_occluder) {
				if (a_occluder)
					AddOccluderTop(a_program, a_occluder, needOpen);
			});
			if (!needOpen)
				Emit(a_program, kClose);
		};
		if (!a_startRoom) {
			addOccluders(frame.unbound, graph->graph, kGraphOccluders);
		} else {
			Program start;
			Reset(start);
			addOccluders(start, a_startRoom, kRoomOccluders);
			// An earlier walk may have reached this room through a portal. The start is in it, so its own program replaces that one, as
			// the engine's map insert does (AE 76122).
			const auto found = FindRoom(a_startRoom);
			frame.rooms[found < 0 ? AddRoom(a_startRoom) : static_cast<std::uint32_t>(found)] = std::move(start);
		}
		std::deque<const void*> queue{ a_startRoom };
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
			if (notes)
				Note("  in {}: {} ops, {} sets", SpaceName(room), ProgramAt(index, unbound).freeOp, ProgramAt(index, unbound).freePlane);
			const void* owner = unbound ? graph->graph : room;
			Each(owner, unbound ? kGraphPortals : kRoomPortals, [&](const void* a_portal) {
				if (!a_portal)
					return;
				const auto* portal = Obj(a_portal);
				const void* shared = At<const void*>(portal, kPortalShared);
				const void* other = At<const void*>(portal, kPortalRoomA);
				if (other == room)
					other = At<const void*>(portal, kPortalRoomB);
				const auto noteResult = [&](const char* a_result) {
					if (notes)
						Note("    portal {} to {}: {}", a_portal, SpaceName(other), a_result);
				};
				if (frame.crossed.contains(shared))
					return noteResult("crossed already");
				const Program& from = ProgramAt(index, unbound);
				// The process's vfunc 0xD8: the camera's WithinFrustumDistFirst, a light's sphere (SphereSees).
				if (!from.skipView && !(sphere ? SphereSees(*sphere, a_portal) : WithinFrustumDistFirst(a_portal, camera.view, camera.eye)))
					return noteResult("outside the view");
				if (!TestQuadProgram(from, a_portal))
					return noteResult("outside this space's program");
				if (other == room)
					return;
				noteResult(other == a_startRoom ? "seen, back to the start" : "seen");
				if (other != a_startRoom) {
					queue.push_back(other);
					if (!other)
						BuildUnbound(index, unbound, a_portal);
					else
						BuildRoom(other, index, unbound, a_portal);
				}
				frame.crossed.insert(shared);
			});
		}
	}

	void PortalWalk::AddOccluders(Program& a_program, const void* a_owner, std::size_t a_head, const Program* a_parent)
	{
		Each(a_owner, a_head, [&](const void* a_occluder) {
			if (a_occluder)
				AddOccluderRoom(a_program, a_occluder, a_parent);
		});
	}

	void PortalWalk::OrPath(Program& a_program, const Program& a_parent, const void* a_owner, std::size_t a_occluders, const void* a_portal)
	{
		ReopenAsOr(a_program);
		const bool andOpen = a_parent.freeOp != 0 || !graph->List(a_owner, a_occluders).empty();
		if (andOpen)
			Emit(a_program, kAnd);
		if (a_parent.freeOp != 0)
			Merge(a_program, a_parent);
		AddPortal(a_program, a_portal);
		AddOccluders(a_program, a_owner, a_occluders, &a_parent);
		Emit(a_program, kClose);
		if (andOpen)
			Emit(a_program, kClose);
	}

	void PortalWalk::BuildRoom(const void* a_room, std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal)
	{
		std::int32_t found = FindRoom(a_room);
		if (found >= 0 && frame.rooms[found].freeOp != 0) {
			auto& g = frame.rooms[found];
			const Program& f = ProgramAt(a_parent, a_parentUnbound);
			OrPath(g, f, a_room, kRoomOccluders, a_portal);
			return;
		}
		if (found < 0)
			found = static_cast<std::int32_t>(AddRoom(a_room));
		auto& g = frame.rooms[found];
		const Program& f = ProgramAt(a_parent, a_parentUnbound);
		Reset(g);
		// The operator limit: a parent past it is dropped (the child then skips the view test).
		const Program* parent = f.freeOp <= kMaxParentOps ? &f : nullptr;
		const bool andOpen = (parent && parent->freeOp != 0) || !graph->List(a_room, kRoomOccluders).empty();
		if (andOpen)
			Emit(g, kAnd);
		if (parent && parent->freeOp != 0) {
			CopyMasked(temp, *parent, a_portal);
			Merge(g, temp);
		}
		AddPortal(g, a_portal);
		AddOccluders(g, a_room, kRoomOccluders, parent);
		if (andOpen) {
			if (g.freeOp == 1)
				Reset(g);
			else
				Emit(g, kClose);
		}
		const auto& flags = edgeFlags[a_portal];
		if (!parent || parent->skipView || (parent->freeOp == 0 && Unclipped(flags)))
			g.skipView = true;
	}

	void PortalWalk::BuildUnbound(std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal)
	{
		auto& u = frame.unbound;
		const Program& f = ProgramAt(a_parent, a_parentUnbound);
		if (u.freeOp == 0) {
			const bool andOpen = f.freeOp != 0 || !graph->List(graph->graph, kGraphOccluders).empty();
			if (andOpen)
				Emit(u, kAnd);
			if (f.freeOp != 0) {
				CopyMasked(temp, f, a_portal);
				Merge(u, temp);
			}
			AddPortal(u, a_portal);
			AddOccluders(u, graph->graph, kGraphOccluders, &f);
			if (andOpen)
				Emit(u, kClose);
			if (f.freeOp == 0 && Unclipped(edgeFlags[a_portal]))
				u.skipView = true;
		} else {
			OrPath(u, f, graph->graph, kGraphOccluders, a_portal);
		}
	}

	std::array<float, 3> PortalWalk::SetCamera(const std::byte* a_camera)
	{
		std::memcpy(cameraBytes.data(), a_camera, cameraBytes.size());
		a_camera = cameraBytes.data();
		// The process's planes (NiCullingProcess::SetFrustum through the camera) and AE 76165's camera-relative copy.
		camera.camera = a_camera;
		const auto& world = *reinterpret_cast<const RE::NiTransform*>(a_camera + kCameraRotation);  // lifetime-ok: the walk's copy
		const auto& frustum = *reinterpret_cast<const RE::NiFrustum*>(a_camera + kCameraFrustum);   // lifetime-ok: the walk's copy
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

	bool PortalWalk::ShapeWithin(const void* a_shape, const PlaneSet& a_set, bool a_completely) const
	{
		const auto kind = graph->BoundOf(a_shape);
		const auto* bytes = graph->Bytes(a_shape);
		return a_completely ? Ports::CompletelyWithin(kind, bytes, a_set) : Ports::Within(kind, bytes, a_set);
	}

	bool PortalWalk::SphereSees(const Sphere& a_sphere, const void* a_portal) const
	{
		// TestBaseVisibility2 (AE 108607) uses the portal's sphere. Outside the light's sphere culls. With +0x30200 set, the light's
		// second hemisphere, every sphere inside is seen.
		const auto* portal = Obj(a_portal);
		const float cx = At<float>(portal, kShapeCentre), cy = At<float>(portal, kShapeCentre + 4), cz = At<float>(portal, kShapeCentre + 8);
		const float hx = At<float>(portal, kShapeHalfX), hy = At<float>(portal, kShapeHalfY);
		const float r = hx > hy ? hx : hy;
		const float dx = cx - a_sphere.centre.x, dy = cy - a_sphere.centre.y, dz = cz - a_sphere.centre.z;
		const float outside = (std::sqrt((dy * dy + dx * dx) + dz * dz) - r) - a_sphere.radius;
		if (outside >= 0.0f)
			return false;
		const auto& n = a_sphere.plane;
		const float side = ((cy * n[1] + cx * n[0]) + cz * n[2]) - n[3];
		if (!(side - r >= 0.0f) || a_sphere.bothSides)
			return true;
		return side > 0.0f;
	}

	void PortalWalk::RunMain(const Portals::GraphCopy& a_graph, const std::byte* a_camera, const void* a_cameraRoom)
	{
		graph = &a_graph;
		edgeFlags = a_graph.edgeFlags;
		Clear();
		states.clear();  // AE 13409, before the walk
		boxes.clear();
		const auto point = SetCamera(a_camera);
		// Judge the graph's planes before the walk, as the actor culler does (AE 106433). A linked pair needs its neighbour accepted.
		Each(graph->graph, kGraphOccluders, [&](const void* a_occluder) {
			if (a_occluder && graph->IsPlane(a_occluder)) {
				const bool judged = PlaneJudged(a_occluder);
				states[a_occluder] = judged ? 1 : 2;
				Note("graph occluder plane {}: {}", a_occluder, judged ? "used" : "not used");
			}
		});
		// From the last camera room alone while it holds the near plane's centre, else from every room that does, else from unbound space.
		// Each walk starts unbound space's program again, so after several it lacks the paths of all but the last.
		if (a_cameraRoom && std::ranges::contains(graph->rooms, a_cameraRoom) && graph->RoomHolds(a_cameraRoom, point.data())) {
			Walk(a_cameraRoom, true);
			frame.cameraRoom = a_cameraRoom;
		} else {
			for (const void* room : graph->rooms)
				if (room && graph->RoomHolds(room, point.data())) {
					Walk(room, !frame.cameraRoom);
					if (!frame.cameraRoom)
						frame.cameraRoom = room;
				}
		}
		if (!frame.cameraRoom)
			Walk(nullptr, true);
		frame.nearPoint = point;
		// CalculateAndDrawShadowCasterLights finalizes unbound space's before the lists take their copies.
		Finalize(frame.unbound);
	}

	void PortalWalk::RunLight(const std::byte* a_camera, const Sphere& a_sphere, const EdgeFlags& a_edgeFlags, const void* a_lightRoom)
	{
		edgeFlags = a_edgeFlags;
		Clear();
		// The box refinement keeps the main camera's planes, and the occluders the main walk's and the earlier lights' states.
		const PlaneSet relative = camera.relative;
		const auto point = SetCamera(a_camera);
		camera.relative = relative;
		camera.view = {};
		sphere = &a_sphere;
		// As the engine does for a light (AE 106400, SE 99752): from its last room first, while that room holds the start point, then from every
		// other room that does, else from unbound space. Each start counts as the first, so what is seen of unbound space is the last one's.
		const void* start = a_lightRoom && std::ranges::contains(graph->rooms, a_lightRoom) && graph->RoomHolds(a_lightRoom, point.data()) ? a_lightRoom : nullptr;
		if (start)
			Walk(start, true);
		for (const void* room : graph->rooms)
			if (room && room != start && graph->RoomHolds(room, point.data())) {
				Walk(room, true);
				if (!start)
					start = room;
			}
		if (!start)
			Walk(nullptr, true);
		frame.cameraRoom = start;
		sphere = nullptr;
	}

	void PortalWalk::EncodeMain(const Portals::RoomIndex& a_shared, std::vector<std::uint32_t>& a_words)
	{
		BuildShared(a_shared);
		Encode(a_words, true);
	}

	void PortalWalk::Clear()
	{
		frame.visibleUnbound = false;
		frame.roomKeys.clear();
		frame.rooms.clear();
		frame.accumulated.clear();
		frame.cameraRoom = nullptr;
		frame.crossed.clear();
	}

	void PortalWalk::Encode(std::vector<std::uint32_t>& a_words, bool a_main) const
	{
		const auto roomCount = static_cast<std::uint32_t>(graph->rooms.size());
		// The main walk's extra programs follow the rooms'.
		const std::uint32_t sharedCount = a_main ? static_cast<std::uint32_t>(graph->shared.size()) : 0u;
		const std::uint32_t count = 1 + roomCount + (a_main ? sharedCount + 1 : 0u);
		// Unbound space, then each room with its own cull mode, which BSMultiBoundRoom::OnVisible gives its children's process.
		std::vector<PortalModel::EncodeEntry> entries(count);
		for (std::uint32_t p = 0; p < 1 + roomCount; ++p) {
			const void* room = p ? graph->rooms[p - 1] : nullptr;
			entries[p].program = p ? (room ? RoomProgram(room) : nullptr) : &frame.unbound;
			entries[p].cullMode = room ? static_cast<std::uint32_t>(reinterpret_cast<const RE::BSMultiBoundNode*>(Obj(room))->GetRuntimeData().cullingMode) : 0u;  // lifetime-ok: the graph copy's bytes
			entries[p].room = p != 0;
		}
		if (a_main) {
			// Each shared node's frustum, when a popped room has its portal. BSPortalSharedNode::OnVisible leaves the process's cull mode.
			for (std::uint32_t k = 0; k < sharedCount; ++k)
				entries[1 + roomCount + k].program = frame.sharedReached[k] ? &frame.shared[k] : nullptr;
			// The always-render children: ShadowSceneNode::OnVisible culls them last, with the list process's frustum cleared once it has
			// gone through a popped room (AE 106322+0x279, AE 106322+0x3b0), else with unbound space's still in place.
			static const Program kViewOnly{};
			auto& last = entries[count - 1];
			last.program = frame.accumulated.empty() ? &frame.unbound : &kViewOnly;
		}
		// A program it cannot lower is logged and not thrown.
		PortalModel::Encode(camera.view, entries, a_words, [](const PortalModel::EncodeError& a_error) {
			static std::atomic<std::uint64_t> rejected{ 0 };  // the game half and the render side both encode
			if (const auto count = rejected.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(count))
				logger::error("[DCLF] portal program {} not lowered ({}); accepting its bounds. Occurrences: {}", a_error.program, a_error.what, count);
		});
	}
}
