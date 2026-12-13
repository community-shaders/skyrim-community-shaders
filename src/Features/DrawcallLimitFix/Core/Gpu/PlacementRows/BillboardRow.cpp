// The turn of geometry under billboards: what it starts from, and the world it gives for a camera.

#include "Features/DrawcallLimitFix/Core/Gpu/PlacementRows/BillboardRow.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"

#include <bit>
#include <cmath>
#include <limits>

namespace DCLF::PlacementRows
{
	namespace
	{
		void StoreRows(const RE::NiTransform& a_transform, std::array<float, 4>* a_out)
		{
			const auto& t = a_transform.translate;
			const float translate[3]{ t.x, t.y, t.z };
			for (int row = 0; row < 3; ++row) {
				for (int k = 0; k < 3; ++k)
					a_out[row][k] = a_transform.rotate.entry[row][k] * a_transform.scale;
				a_out[row][3] = translate[row];
			}
		}

		void BoundOf(const float (&a_world)[12], const std::array<float, 4>& a_model, float (&a_out)[4])
		{
			for (int row = 0; row < 3; ++row)
				a_out[row] = a_world[row * 4] * a_model[0] + a_world[row * 4 + 1] * a_model[1] + a_world[row * 4 + 2] * a_model[2] + a_world[row * 4 + 3];
			a_out[3] = a_model[3] * std::sqrt(a_world[0] * a_world[0] + a_world[4] * a_world[4] + a_world[8] * a_world[8]);
		}

		// a_a = a_a * a_b, both 3x4 by rows.
		void Multiply(float (&a_a)[12], const float* a_b)
		{
			for (int row = 0; row < 3; ++row) {
				const float a[3]{ a_a[row * 4], a_a[row * 4 + 1], a_a[row * 4 + 2] };
				for (int k = 0; k < 4; ++k)
					a_a[row * 4 + k] = a[0] * a_b[k] + a[1] * a_b[4 + k] + a[2] * a_b[8 + k] + (k == 3 ? a_a[row * 4 + 3] : 0.0f);
			}
		}

		/** @brief Grows a_bound to hold a sphere too. */
		void Enclose(RE::NiBound& a_bound, const RE::NiPoint3& a_center, float a_radius)
		{
			const auto toward = a_center - a_bound.center;
			const float distance = toward.Length();
			if (distance + a_radius <= a_bound.radius)
				return;
			if (distance + a_bound.radius <= a_radius) {
				a_bound.center = a_center;
				a_bound.radius = a_radius;
				return;
			}
			const float radius = (distance + a_radius + a_bound.radius) * 0.5f;
			a_bound.center += toward * ((radius - a_bound.radius) / distance);
			a_bound.radius = radius;
		}

		/** @brief a_object's lag from its rest, in its parent's space, and zero without a controller that makes it lag. */
		RE::NiPoint3 LagOf(const RE::NiAVObject& a_object)
		{
			// BSLagBoneController: the rest translation its first update takes, after which the last update's time is no longer the lowest float.
			constexpr std::size_t kLastTime = 0x28, kRest = 0x58;
			static const REL::Relocation<const RE::NiRTTI*> lagRtti{ RE::NiRTTI_BSLagBoneController };
			for (const auto* controller = a_object.GetControllers(); controller; controller = controller->GetNext())
				if (controller->GetRTTI() == lagRtti.get() && Engine::At<float>(controller, kLastTime) != std::numeric_limits<float>::lowest())
					return a_object.local.translate - Engine::At<RE::NiPoint3>(controller, kRest);
			return {};
		}

		struct Bone
		{
			RE::NiTransform toSkin;  // from the billboard to the skin's space, every lag at rest
			RE::NiPoint3 lag;        // in the world
		};

		/**
		 * @brief The skin's bones, and the sphere around their own spheres in a_billboard's space. Empty unless every bone hangs under
		 * a_billboard.
		 *
		 * A lagging bone trails behind in the world, whichever way the billboard faces. Its controller writes that as a local translation,
		 * through the world rotation the billboard had then, and only a cull turns that one: the lag goes back to the world through it.
		 */
		void BonesUnder(const RE::NiNode& a_billboard, const RE::NiSkinInstance& a_skin, std::vector<Bone>& a_out, RE::NiBound& a_bound)
		{
			a_out.clear();
			const auto* data = a_skin.skinData.get();
			const std::uint32_t count = data && a_skin.bones ? data->GetBoneCount() : 0;
			if (!count)
				return;
			// From the billboard down and not from each bone up: a skin kept from an earlier skeleton names freed bones, which this only
			// compares.
			struct Below
			{
				const RE::NiAVObject* object;
				RE::NiTransform relative;  // every lag at rest
				RE::NiPoint3 lag;
			};
			static thread_local std::vector<Below> nodes;
			nodes.clear();
			nodes.push_back({ &a_billboard, RE::NiTransform{}, {} });
			for (std::size_t at = 0; at < nodes.size(); ++at) {
				const auto* node = const_cast<RE::NiAVObject*>(nodes[at].object)->AsNode();
				if (!node)
					continue;
				const RE::NiTransform relative = nodes[at].relative;
				const RE::NiPoint3 above = nodes[at].lag;
				for (const auto& child : node->GetChildren())
					if (child) {
						const auto lag = LagOf(*child);
						auto local = child->local;
						local.translate -= lag;
						nodes.push_back({ child.get(), relative * local, above + relative.rotate * lag * relative.scale });
					}
			}
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto found = std::ranges::find(nodes, a_skin.bones[i], &Below::object);
				if (found == nodes.end() || found == nodes.begin()) {
					a_out.clear();
					return;
				}
				a_out.push_back({ found->relative * data->GetBoneDataSkinToBone(i), a_billboard.world.rotate * found->lag * a_billboard.world.scale });
				const auto& bound = data->GetBoneDataBound(i);
				// The turn decides where the lag points in the billboard's space, so the sphere grows by its length all around.
				const auto center = found->relative * bound.center;
				const float radius = bound.radius * found->relative.scale + found->lag.Length();
				if (i)
					Enclose(a_bound, center, radius);
				else
					a_bound.center = center, a_bound.radius = radius;
			}
		}
	}

	std::uint32_t BillboardFaceMode(const void* a_node)
	{
		return Engine::At<std::uint16_t>(a_node, 0x128) & 7u;
	}

	RE::NiMatrix3 TurnedRotation(const RE::NiMatrix3& a_base, const RE::NiPoint3& a_pivot, std::uint32_t a_mode, const Viewer& a_camera)
	{
		const auto bits = [](std::uint32_t a_bits) { return std::bit_cast<float>(a_bits); };
		const float kShort = bits(0x358637bdu), kNear = bits(0x3a83126fu), kAligned = bits(0x3f7fffefu), kPi = bits(0x40490fdbu), kFlat = bits(0x2b8cbcccu);
		using V = RE::NiPoint3;
		const auto dot = [](const V& a, const V& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
		// v * M (a row vector): the vector in M's frame when M's columns are its axes.
		const auto inFrame = [](const V& v, const RE::NiMatrix3& m) {
			const auto& e = m.entry;
			return V{ v.x * e[0][0] + v.y * e[1][0] + v.z * e[2][0], v.x * e[0][1] + v.y * e[1][1] + v.z * e[2][1], v.x * e[0][2] + v.y * e[1][2] + v.z * e[2][2] };
		};
		const auto columns = [](const V& x, const V& y, const V& z) {
			RE::NiMatrix3 m;
			m.entry[0][0] = x.x, m.entry[0][1] = y.x, m.entry[0][2] = z.x;
			m.entry[1][0] = x.y, m.entry[1][1] = y.y, m.entry[1][2] = z.y;
			m.entry[2][0] = x.z, m.entry[2][1] = y.z, m.entry[2][2] = z.z;
			return m;
		};
		RE::NiMatrix3 base = a_base;
		V toward{ -a_camera.forward.x, -a_camera.forward.y, -a_camera.forward.z };
		V up = a_camera.up, right = a_camera.right;
		bool turned = true;
		if (a_mode == 3 || a_mode == 4) {
			// FUN_140d3f240: the axes turned by the rotation taking toward onto the direction from the pivot to the camera.
			V d{ a_camera.eye.x - a_pivot.x, a_camera.eye.y - a_pivot.y, a_camera.eye.z - a_pivot.z };
			const float lengthSq = d.y * d.y + d.x * d.x + d.z * d.z;
			if (lengthSq < kNear) {
				turned = false;
			} else {
				const float length = std::sqrt(lengthSq);
				d = length <= kShort ? V{} : V{ d.x / length, d.y / length, d.z / length };
				const float cosine = dot(toward, d);
				if (cosine < kAligned) {
					const float angle = -1.0f < cosine ? (1.0f <= cosine ? 0.0f : std::acos(cosine)) : kPi;
					V n{ toward.z * d.y - toward.y * d.z, toward.x * d.z - toward.z * d.x, toward.y * d.x - toward.x * d.y };
					const float nLength = std::sqrt(n.y * n.y + n.x * n.x + n.z * n.z);
					n = nLength <= kShort ? V{} : V{ n.x / nLength, n.y / nLength, n.z / nLength };
					const float sn = std::sin(angle), c = std::cos(angle), k = 1.0f - c;
					const float xy = n.y * n.x * k, xz = n.z * n.x * k, yz = n.z * n.y * k;
					const float q[3][3]{ { n.x * n.x * k + c, n.z * sn + xy, xz - n.y * sn }, { xy - n.z * sn, n.y * n.y * k + c, n.x * sn + yz },
						{ n.y * sn + xz, yz - n.x * sn, n.z * n.z * k + c } };
					const auto apply = [&](const V& v) {
						return V{ q[0][0] * v.x + q[0][1] * v.y + q[0][2] * v.z, q[1][0] * v.x + q[1][1] * v.y + q[1][2] * v.z, q[2][0] * v.x + q[2][1] * v.y + q[2][2] * v.z };
					};
					toward = d;
					up = apply(up);
					right = apply(right);
				}
			}
		}
		const V a = inFrame(toward, base), u = inFrame(up, base), r = inFrame(right, base);
		RE::NiMatrix3 m;  // the identity
		if (!turned) {
		} else if (a_mode == 0 || a_mode == 3) {
			// ALWAYS_FACE_CAMERA, ALWAYS_FACE_CENTER: about the toward axis until the right axis has no base-frame y.
			const float length = std::sqrt(r.y * r.y + u.y * u.y);
			V x, y;
			if (length <= kShort) {
				x = { -r.x, -r.y, -r.z };
				y = { -u.x, -u.y, -u.z };
			} else {
				const float c = u.y / length, sn = -(r.y / length);
				x = { r.x * c + u.x * sn, r.y * c + u.y * sn, r.z * c + u.z * sn };
				y = { u.x * c - r.x * sn, u.y * c - r.y * sn, u.z * c - r.z * sn };
			}
			m = columns(x, y, a);
		} else if (a_mode == 2 || a_mode == 4) {
			// RIGID_FACE_CAMERA, RIGID_FACE_CENTER: the camera's axes exactly.
			m = columns(r, u, a);
		} else if (a_mode == 1) {
			// ROTATE_ABOUT_UP: about the base's y toward the camera.
			const V d = inFrame(V{ a_camera.eye.x - a_pivot.x, a_camera.eye.y - a_pivot.y, a_camera.eye.z - a_pivot.z }, base);
			const float length = std::sqrt(d.z * d.z + d.x * d.x);
			if (kFlat <= length)
				m = columns({ d.z / length, 0.0f, -(d.x / length) }, { 0.0f, 1.0f, 0.0f }, { d.x / length, 0.0f, d.z / length });
		} else if (a_mode == 5) {
			// BSROTATE_ABOUT_UP: the base rotation dropped, about the world's z toward the camera.
			base = RE::NiMatrix3();
			const float dx = a_camera.eye.x - a_pivot.x, dy = a_camera.eye.y - a_pivot.y;
			const float length = std::sqrt(dy * dy + dx * dx);
			if (kFlat <= length)
				m = columns({ -(dy / length), dx / length, 0.0f }, { dx / length, dy / length, 0.0f }, { 0.0f, 0.0f, 1.0f });
		}
		return base * m;
	}

	Turn SampleTurn(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out)
	{
		// The vtable and not netimmerse_cast: every sampled geometry's chain is walked.
		static const std::uintptr_t billboard = REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiBillboardNode[0] }.address();
		const auto above = [](const RE::NiAVObject* a_object) {
			const RE::NiNode* node = a_object->parent;
			while (node && Engine::At<std::uintptr_t>(node, 0) != billboard)
				node = node->parent;
			return node;
		};
		const RE::NiNode* node = above(&a_geometry);
		if (!node || ParticleGeometryType(static_cast<std::uint8_t>(a_geometry.GetType().get())))
			return nullptr;
		// From the geometry up: each billboard with the transform from it to the one below.
		static thread_local std::vector<std::pair<const RE::NiNode*, RE::NiTransform>> chain;
		chain.clear();
		for (const RE::NiAVObject* below = &a_geometry; node; below = node, node = above(node)) {
			RE::NiTransform relative = below->local;
			for (const RE::NiNode* between = below->parent; between != node; between = between->parent)
				relative = between->local * relative;
			chain.emplace_back(node, relative);
		}
		RE::NiBound bound = a_geometry.GetModelData().modelBound;
		static thread_local std::vector<Bone> bones;
		bones.clear();
		if (const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get())
			BonesUnder(*chain.front().first, *skin, bones, bound);
		auto rows = std::make_shared<TurnRows>(4 * (chain.size() + 1) + 6 * bones.size());
		// The outermost node's base as 0x140d3e650 rebuilds it before turning.
		const auto* outermost = chain.back().first;
		StoreRows(outermost->parent ? outermost->parent->world * outermost->local : outermost->local, rows->data());
		auto* next = rows->data() + 3 * (chain.size() + 1);
		for (const auto& bone : bones) {
			StoreRows(bone.toSkin, next);
			RE::NiTransform lag;
			lag.translate = bone.lag;
			StoreRows(lag, next + 3);
			next += 6;
		}
		auto* model = next;
		for (std::size_t i = 0; i < chain.size(); ++i) {
			const auto& [at, relative] = chain[chain.size() - 1 - i];
			StoreRows(relative, rows->data() + 3 * (i + 1));
			model[1 + i] = { static_cast<float>(BillboardFaceMode(at)), static_cast<float>(chain.size()), 0.0f, 0.0f };
		}
		// A skin's model bound is empty in the file: its sphere is the bones', put in the geometry's space, which the turn takes it from.
		if (const auto& last = chain.front().second; !bones.empty() && last.scale > 0.0f) {
			bound.center = last.rotate.Transpose() * (bound.center - last.translate) / last.scale;
			bound.radius /= last.scale;
		}
		model[0] = { bound.center.x, bound.center.y, bound.center.z, bound.radius };
		std::memcpy(a_out.world, rows->data(), sizeof(a_out.world));
		for (std::size_t i = 1; i <= chain.size(); ++i)
			Multiply(a_out.world, (*rows)[3 * i].data());
		std::memcpy(a_out.previousWorld, a_out.world, sizeof(a_out.world));
		BoundOf(a_out.world, model[0], a_out.bound);
		return rows;
	}

	void TurnTo(const TurnRows& a_turn, const float* a_rows, const Viewer& a_camera, float (&a_world)[12], float (&a_bound)[4], float* a_palette)
	{
		const std::uint32_t billboards = TurnBillboards(a_turn);
		const auto* model = a_turn.data() + TurnBlendedRows(a_turn);
		std::memcpy(a_world, a_rows, sizeof(a_world));
		for (std::uint32_t i = 1; i <= billboards; ++i) {
			// The matrices carry their uniform scale, which the turn leaves alone.
			const float scale = std::sqrt(a_world[0] * a_world[0] + a_world[4] * a_world[4] + a_world[8] * a_world[8]);
			if (scale > 0.0f) {
				RE::NiMatrix3 base;
				for (int row = 0; row < 3; ++row)
					for (int k = 0; k < 3; ++k)
						base.entry[row][k] = a_world[row * 4 + k] / scale;
				const auto turned = TurnedRotation(base, { a_world[3], a_world[7], a_world[11] }, static_cast<std::uint32_t>(model[i][0]), a_camera);
				for (int row = 0; row < 3; ++row)
					for (int k = 0; k < 3; ++k)
						a_world[row * 4 + k] = turned.entry[row][k] * scale;
			}
			if (i == billboards) {
				const float* bone = a_rows + 12 * (std::size_t(billboards) + 1);
				for (std::uint32_t count = TurnBones(a_turn); count; --count, bone += 24, a_palette += 12) {
					float rows[12];
					std::memcpy(rows, a_world, sizeof(rows));
					Multiply(rows, bone);
					for (int row = 0; row < 3; ++row)
						rows[row * 4 + 3] += bone[12 + row * 4 + 3];
					std::memcpy(a_palette, rows, sizeof(rows));
				}
			}
			Multiply(a_world, a_rows + 12 * std::size_t(i));
		}
		BoundOf(a_world, model[0], a_bound);
	}
}
