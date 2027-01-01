#include "Features/DrawcallLimitFix/Features/Particles/ParticleSnapshots.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

namespace DCLF::Features::Particles::ParticleSnapshots
{
	using Engine::At;

	QuadSnapshots quadSnapshots;
	StripSnapshots stripSnapshots;

	namespace
	{
		// NiParticleSystem's slots, and what they hold (AE 74501, AE 74502).
		constexpr std::size_t kUpdateDownwardSlot = 0x2C;
		constexpr std::size_t kUpdateSelectedSlot = 0x2D;
		constexpr Engine::Offset kUpdateDownward{ { 74501 }, { 72801 } };
		constexpr Engine::Offset kUpdateSelected{ { 74502 }, { 72802 } };
		// NiParticles +0x160: four distances (ushort) of the draw's per-particle fade by the camera's distance (AE 71101).
		constexpr std::size_t kParticlesFadeDistances = 0x160;
		// AE 77463: rotated particles with faded alpha at or under this get no size.
		constexpr float kRotatedAlphaCut = 0.05f;
		constexpr float kColourScale = 255.0f;
		// SetupGeometry's IndexedTexCoord block holds 0x80 rows, zero past the data's offsets.
		constexpr std::uint32_t kSubtextureRows = 0x80;

		// a_distances: kParticlesFadeDistances.
		float DistanceFade(const float (&a_distances)[4], const float (&a_eye)[3], const float (&a_position)[3])
		{
			const float farStart = a_distances[1];
			const float dy = a_eye[1] - a_position[1], dx = a_eye[0] - a_position[0], dz = a_eye[2] - a_position[2];
			const float distance = std::sqrt(dy * dy + dx * dx + dz * dz);
			if ((distance < a_distances[0] || farStart <= 0.0f) && a_distances[3] < distance) {
				if (distance < farStart || farStart <= 0.0f) {
					if (distance <= a_distances[2])
						return (distance - a_distances[3]) / (a_distances[2] - a_distances[3]);
					return 1.0f;
				}
				return 1.0f - (distance - farStart) / (a_distances[0] - farStart);
			}
			return 0.0f;
		}

		// Each channel times 255, truncated, its low byte. Red is lowest.
		std::uint32_t PackColour(const float (&a_colour)[4], float a_fade)
		{
			const auto channel = [](float a_value) { return static_cast<std::uint32_t>(static_cast<std::int64_t>(a_value * kColourScale)); };
			return (((channel(a_fade * a_colour[3]) << 8 | (channel(a_colour[2]) & 0xFF)) << 8 | (channel(a_colour[1]) & 0xFF)) << 8) |
			       (channel(a_colour[0]) & 0xFF);
		}

		// Farthest first. The engine's order at equal depth (AE 71490) decides how particles blend, so not std::sort.
		void SortByDepth(std::uint16_t* a_order, const float* a_depth, int a_first, int a_last)
		{
			while (true) {
				const std::uint16_t pivot = a_order[a_first];
				const float pivotDepth = a_depth[pivot];
				int low = a_first, high = a_last;
				while (low < high) {
					while (a_depth[a_order[high]] <= pivotDepth && low < high)
						--high;
					if (low != high)
						a_order[low++] = a_order[high];
					while ((pivotDepth < a_depth[a_order[low]] || pivotDepth == a_depth[a_order[low]]) && low < high)
						++low;
					if (low != high)
						a_order[high--] = a_order[low];
				}
				a_order[low] = pivot;
				if (a_first < low)
					SortByDepth(a_order, a_depth, a_first, low - 1);
				if (a_last <= low)
					return;
				a_first = low + 1;
			}
		}

		// Its octahedral map, two snorm16.
		std::uint32_t PackDirection(const float (&a_direction)[3])
		{
			const float sum = std::abs(a_direction[0]) + std::abs(a_direction[1]) + std::abs(a_direction[2]);
			if (!(sum > 0.0f))
				return 0;
			float x = a_direction[0] / sum, y = a_direction[1] / sum;
			if (a_direction[2] < 0.0f) {
				const float folded = (1.0f - std::abs(y)) * (x < 0.0f ? -1.0f : 1.0f);
				y = (1.0f - std::abs(x)) * (y < 0.0f ? -1.0f : 1.0f);
				x = folded;
			}
			const auto snorm = [](float a_value) { return static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(std::clamp(a_value, -1.0f, 1.0f) * 32767.0f))); };
			return snorm(x) | std::uint32_t(snorm(y)) << 16;
		}

		void RectOf(const RE::NiParticlesData& a_data, std::uint32_t a_particle, float (&a_rect)[4])
		{
			const auto& p = a_data.GetParticlesRuntimeData();
			if (!p.subTextureOffsetsCount) {
				a_rect[0] = a_rect[2] = 0.0f;
				a_rect[1] = a_rect[3] = 1.0f;
				return;
			}
			const std::uint32_t subtextures = p.subtextureOffsets ? std::min(p.subTextureOffsetsCount, kSubtextureRows) : 0u;
			const std::uint32_t index = p.textureIndices ? p.textureIndices[a_particle] : 0u;
			if (index < subtextures) {
				const auto& offset = p.subtextureOffsets[index];
				a_rect[0] = offset.red;
				a_rect[1] = offset.green;
				a_rect[2] = offset.blue;
				a_rect[3] = offset.alpha;
			} else {
				std::fill_n(a_rect, 4, 0.0f);
			}
		}

		/** @brief AE 77464: each particle's ring of points from its oldest. False when strips past kMaxStripPoints were left out. */
		bool FillStrips(const RE::NiParticlesData& a_data, std::vector<float>& a_rows)
		{
			const auto* strips = At<const RE::StripData*>(&a_data, Engine::kStripDataStrips);
			const auto& p = a_data.GetParticlesRuntimeData();
			std::uint32_t first = 0;
			for (std::uint32_t i = 0; strips && i < p.numVertices; ++i) {
				const auto& strip = strips[i];
				const std::uint32_t points = strip.pointCount;
				if (points < 2 || !strip.ptRingBuffer || strip.ptCapacity <= 0)
					continue;
				if (first + points > kMaxStripPoints)
					return false;
				float rect[4];
				RectOf(a_data, i, rect);
				const float step = 1.0f / (static_cast<float>(strip.segmentCount) - 1.0f);
				float u = 0.0f;
				a_rows.resize(std::size_t(first + points) * kRowsPerStripPoint * 4);
				auto* row = a_rows.data() + std::size_t(first) * kRowsPerStripPoint * 4;
				for (std::uint32_t k = 0; k < points; ++k) {
					const auto& point = strip.ptRingBuffer[(static_cast<std::uint16_t>(strip.headIndex) + k) % static_cast<std::uint32_t>(strip.ptCapacity)];
					for (int v = 0; v < 4; ++v) {
						row[v * 4 + 0] = point.verts[v].x;
						row[v * 4 + 1] = point.verts[v].y;
						row[v * 4 + 2] = point.verts[v].z;
					}
					const float white[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
					const float colour[4]{ point.pointColor.red, point.pointColor.green, point.pointColor.blue, point.pointColor.alpha };
					row[3] = std::bit_cast<float>(PackColour(p.color ? colour : white, 1.0f));
					row[7] = rect[1] * u + rect[0];
					// The vertex stage expands the normal as a mesh's unorm one, so it is packed for the expanded direction.
					for (int ribbon = 0; ribbon < 2; ++ribbon) {
						const auto& side = point.tangentSideVectors[ribbon];
						row[11 + ribbon * 4] = std::bit_cast<float>(PackDirection({ side.x * 2.0f - 1.0f, side.y * 2.0f - 1.0f, side.z * 2.0f - 1.0f }));
					}
					row[16] = rect[2];
					row[17] = rect[3] + rect[2];
					row[18] = std::bit_cast<float>(first);
					row[19] = std::bit_cast<float>(points);
					u += step;
					row += kRowsPerStripPoint * 4;
				}
				first += points;
			}
			return true;
		}

		/** @brief A system whose last strips are left out. */
		void NoteShortened(const RE::NiParticleSystem& a_system)
		{
			static std::atomic<bool> s_logged = false;
			if (!s_logged.exchange(true))
				logger::warn("[DCLF] particles: '{}' is drawn without its last strips: they have more points than a snapshot holds ({}). Further systems are not logged",
					a_system.name.c_str() ? a_system.name.c_str() : "", kMaxStripPoints);
		}

		void NoteCut(const RE::NiParticleSystem& a_system, std::string_view a_reason)
		{
			NoteDropped("particles", a_reason, a_system.name.c_str() ? a_system.name.c_str() : "");
		}

		const RE::NiParticlesData* DataOf(const RE::NiParticleSystem& a_system)
		{
			return static_cast<const RE::NiParticlesData*>(static_cast<const RE::NiParticles&>(a_system).GetParticlesRuntimeData().particleData.get());
		}

		void FillSystem(const RE::NiParticleSystem& a_system, const RE::NiPoint3& a_centre, System& a_out)
		{
			a_out.world = a_system.world;
			a_out.worldSpace = a_system.GetParticleSystemRuntimeData().isWorldspace;
			const auto& bound = a_system.worldBound;
			a_out.worldBound[0] = bound.center.x;
			a_out.worldBound[1] = bound.center.y;
			a_out.worldBound[2] = bound.center.z;
			a_out.worldBound[3] = bound.radius;
			a_out.modelCentre[0] = a_centre.x;
			a_out.modelCentre[1] = a_centre.y;
			a_out.modelCentre[2] = a_centre.z;
		}

		void Fill(const RE::NiParticleSystem& a_system, Strips& a_slot)
		{
			a_slot.rows.clear();
			if (const auto* data = DataOf(a_system); data && !FillStrips(*data, a_slot.rows))
				NoteShortened(a_system);
			// Strips keep their space: SetupGeometry (AE 107527) folds the bound's centre into the world for quads only.
			FillSystem(a_system, {}, a_slot);
		}

		void Fill(const RE::NiParticleSystem& a_system, Quads& a_slot)
		{
			a_slot.particles.clear();
			a_slot.rotations = a_slot.alignVelocity = a_slot.speedAspect = false;
			if (const auto* data = DataOf(a_system)) {
				const auto& p = data->GetParticlesRuntimeData();
				const std::uint32_t count = std::min<std::uint32_t>(p.numVertices, kMaxQuads);
				if (count && !(p.positions && p.radii && p.sizes))
					NoteCut(a_system, "its particle data has no positions, radii or sizes");
				if (p.positions && p.radii && p.sizes) {
					a_slot.particles.resize(count);
					a_slot.rotations = p.rotationAngles != nullptr;
					a_slot.alignVelocity = p.unk88 != 0;
					a_slot.speedAspect = p.unk89 != 0;
					a_slot.aspect[0] = p.aspectRatio;
					a_slot.aspect[1] = p.speedToAspectAspect2;
					a_slot.aspect[2] = p.speedToAspectAspect1;
					a_slot.aspect[3] = p.speedToAspectSpeed2;
					const RE::NiParticleInfo* info = nullptr;
					if (a_slot.alignVelocity || a_slot.speedAspect)
						if (const auto* psys = netimmerse_cast<RE::NiPSysData*>(const_cast<RE::NiObject*>(static_cast<const RE::NiObject*>(data))))
							info = psys->GetPSysRuntimeData().particleInfo;
					for (std::uint32_t i = 0; i < count; ++i) {
						auto& out = a_slot.particles[i];
						out.position[0] = p.positions[i].x;
						out.position[1] = p.positions[i].y;
						out.position[2] = p.positions[i].z;
						out.size = p.sizes[i] * p.radii[i];
						if (p.color) {
							out.colour[0] = p.color[i].red;
							out.colour[1] = p.color[i].green;
							out.colour[2] = p.color[i].blue;
							out.colour[3] = p.color[i].alpha;
						} else {
							out.colour[0] = out.colour[1] = out.colour[2] = out.colour[3] = 1.0f;
						}
						out.angle = p.rotationAngles ? p.rotationAngles[i] : 0.0f;
						out.velocity[0] = info ? info[i].velocity.x : 0.0f;
						out.velocity[1] = info ? info[i].velocity.y : 0.0f;
						out.velocity[2] = info ? info[i].velocity.z : 0.0f;
						RectOf(*data, i, out.rect);
					}
				}
			}
			FillSystem(a_system, a_system.GetModelData().modelBound.center, a_slot);
			for (std::size_t d = 0; d < 4; ++d)
				a_slot.fadeDistances[d] = static_cast<float>(At<std::uint16_t>(&a_system, kParticlesFadeDistances + 2 * d));
		}

		/** @brief After the engine updated a_system. Any thread. */
		template <class Snapshots>
		void Capture(Snapshots& a_snapshots, const RE::NiParticleSystem& a_system)
		{
			const bool followed = a_snapshots.Write(&a_system, [&](auto& a_slot, LastUpdate& a_last) -> std::optional<std::uint32_t> {
				const float time = a_system.GetParticleSystemRuntimeData().lastUpdate;
				if (a_last.captured && time == a_last.time && std::memcmp(&a_system.world, &a_last.world, sizeof(RE::NiTransform)) == 0)
					return std::nullopt;
				a_last.captured = true;
				a_last.time = time;
				a_last.world = a_system.world;
				Fill(a_system, a_slot);
				// The update moves the nearest BSOrderedNode's bound, by which the blended leaves beside it sort. Fires and waterfalls rely on this.
				static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
				for (const auto* node = a_system.parent; node; node = node->parent)
					if (node->GetRTTI() == orderedRtti.get()) {
						Extensions::PushReservedMove(node, Api::MoveReach::Placements);
						break;
					}
				ScenePublish::NoteParticleSystem(&a_system);
				return 0u;
			});
			// It may not be drawn or in view yet, and the bound this update wrote decides whether it is.
			if (!followed)
				ScenePublish::NoteParticleSystem(&a_system);
		}

		template <std::size_t kSlot, auto& kSnapshots>
		struct UpdateHook
		{
			static void thunk(RE::NiParticleSystem* a_system, RE::NiUpdateData* a_data, std::uint32_t a_arg)
			{
				func(a_system, a_data, a_arg);
				if (a_system)
					Capture(kSnapshots, *a_system);
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static constexpr std::size_t size = kSlot;
		};
	}

	void Install()
	{
		static bool installed = false;
		if (std::exchange(installed, true))
			return;
		const auto note = [](const char* a_class, const REL::VariantID& a_vtable) {
			const auto* slots = reinterpret_cast<const std::uintptr_t*>(a_vtable.address());
			if (slots[kUpdateDownwardSlot] != REL::Offset(kUpdateDownward).address())
				logger::info("[DCLF] particle snapshots: {}::UpdateDownwardPass is hooked by {}; DCLF's thunk chains onto it", a_class, HookSites::ModuleOf(slots[kUpdateDownwardSlot]));
			if (slots[kUpdateSelectedSlot] != REL::Offset(kUpdateSelected).address())
				logger::info("[DCLF] particle snapshots: {}::UpdateSelectedDownwardPass is hooked by {}; DCLF's thunk chains onto it", a_class, HookSites::ModuleOf(slots[kUpdateSelectedSlot]));
		};
		note("NiParticleSystem", RE::VTABLE_NiParticleSystem[0]);
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook<kUpdateDownwardSlot, quadSnapshots>>(RE::VTABLE_NiParticleSystem[0]);
		stl::write_vfunc<kUpdateSelectedSlot, UpdateHook<kUpdateSelectedSlot, quadSnapshots>>(RE::VTABLE_NiParticleSystem[0]);
		note("BSStripParticleSystem", RE::VTABLE_BSStripParticleSystem[0]);
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook<kUpdateDownwardSlot, stripSnapshots>>(RE::VTABLE_BSStripParticleSystem[0]);
		stl::write_vfunc<kUpdateSelectedSlot, UpdateHook<kUpdateSelectedSlot, stripSnapshots>>(RE::VTABLE_BSStripParticleSystem[0]);
		logger::info("[DCLF] particle snapshots installed on NiParticleSystem's and BSStripParticleSystem's updates");
	}

	namespace
	{
		/** @brief For aligned quads the axes and aspect carry over from one particle to the next, in draw order. */
		struct QuadFrame
		{
			float up[3], right[3];
			float plainX[3], plainY[3];
			float axisA[3], axisB[3], normal[3];
			float aspect = 0.0f;
		};

		void FrameOf(const Quads& a_slot, const Camera& a_camera, QuadFrame& a_frame)
		{
			const auto& r = a_slot.world.rotate.entry;
			auto& up = a_frame.up;
			auto& right = a_frame.right;
			for (int j = 0; j < 3; ++j) {
				up[j] = r[1][j] * a_camera.up[1] + a_camera.up[0] * r[0][j] + r[2][j] * a_camera.up[2];
				right[j] = a_camera.right[0] * r[0][j] + a_camera.right[1] * r[1][j] + a_camera.right[2] * r[2][j];
			}
			for (int j = 0; j < 3; ++j) {
				a_frame.plainX[j] = up[j] + right[j];
				a_frame.plainY[j] = up[j] - right[j];
				a_frame.axisA[j] = up[j];
				a_frame.axisB[j] = right[j];
			}
			a_frame.normal[0] = up[2] * right[1] - right[2] * up[1];
			a_frame.normal[1] = up[0] * right[2] - right[0] * up[2];
			a_frame.normal[2] = up[1] * right[0] - right[1] * up[0];
			a_frame.aspect = a_slot.aspect[0];
		}

		// Back to front by distance along the camera's forward (AE 71489, then AE 71490). The engine (AE 77463) takes the camera's forward in the
		// world and the particles' own positions, so under a rotated system its order is not the distance's. Effects were made with that look.
		void OrderBackToFront(std::vector<std::uint16_t>& order, std::vector<float>& depth, const Quads& a_slot, const Camera& a_camera,
			std::uint32_t a_count)
		{
			order.resize(a_count);
			std::iota(order.begin(), order.end(), std::uint16_t{ 0 });
			if (a_count >= 2) {
				depth.resize(a_count);
				for (std::uint32_t i = 0; i < a_count; ++i) {
					const auto& p = a_slot.particles[i].position;
					depth[i] = p[1] * a_camera.forward[1] + p[0] * a_camera.forward[0] + a_camera.forward[2] * p[2];
				}
				SortByDepth(order.data(), depth.data(), 0, static_cast<int>(a_count) - 1);
			}
		}

		void AlignedAxes(const Quads& a_slot, const Particle& a_particle, QuadFrame& a_frame, float (&a_x)[3], float (&a_y)[3])
		{
			auto& axisA = a_frame.axisA;
			auto& axisB = a_frame.axisB;
			const auto& normal = a_frame.normal;
			const auto& v = a_particle.velocity;
			const float onB = v[0] * axisB[0] + v[1] * axisB[1] + v[2] * axisB[2];
			const float onA = v[0] * axisA[0] + v[1] * axisA[1] + v[2] * axisA[2];
			if (a_slot.speedAspect) {
				const float p0 = onA * axisA[0] + onB * axisB[0], p1 = onA * axisA[1] + onB * axisB[1], p2 = onA * axisA[2] + onB * axisB[2];
				const float speed = std::sqrt(p0 * p0 + p2 * p2 + p1 * p1);
				float clamped = a_slot.aspect[3];
				if (speed <= clamped) {
					clamped = speed;
					if (speed <= a_slot.aspect[2])
						clamped = a_slot.aspect[2];
				}
				a_frame.aspect = ((clamped - a_slot.aspect[2]) / (a_slot.aspect[3] - a_slot.aspect[2])) * (a_slot.aspect[1] - a_slot.aspect[0]) + a_slot.aspect[0];
			}
			if (a_slot.alignVelocity) {
				// A along the projected velocity (zero for a zero one), B = A x E. Both carry to the next particle.
				float a[3]{ axisA[0] * onA + onB * axisB[0], axisA[1] * onA + onB * axisB[1], axisA[2] * onA + onB * axisB[2] };
				const float lengthSq = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
				const float length = std::sqrt(lengthSq);
				for (int j = 0; j < 3; ++j)
					a[j] = lengthSq == std::numeric_limits<float>::infinity() ? std::numeric_limits<float>::quiet_NaN() : length != 0.0f ? a[j] / length :
					                                                                                                                       0.0f;
				std::copy_n(a, 3, axisA);
				axisB[0] = normal[2] * a[1] - a[2] * normal[1];
				axisB[1] = normal[0] * a[2] - a[0] * normal[2];
				axisB[2] = normal[1] * a[0] - a[1] * normal[0];
			}
			const float stretch = 1.0f / a_frame.aspect;
			for (int j = 0; j < 3; ++j) {
				a_x[j] = (stretch * axisA[j] + axisB[j]) * a_particle.size;
				a_y[j] = (stretch * axisA[j] - axisB[j]) * a_particle.size;
			}
		}

		void QuadAxes(const Quads& a_slot, const Particle& a_particle, float a_fade, bool a_alignedQuads, QuadFrame& a_frame, float (&a_x)[3], float (&a_y)[3])
		{
			if (a_slot.rotations) {
				const float size = a_fade * a_particle.colour[3] <= kRotatedAlphaCut ? 0.0f : a_particle.size;
				const float sine = std::sin(a_particle.angle), cosine = std::cos(a_particle.angle);
				const float a = (cosine + sine) * size, b = (cosine - sine) * size;
				for (int j = 0; j < 3; ++j) {
					a_x[j] = a * a_frame.right[j] + b * a_frame.up[j];
					a_y[j] = a * a_frame.up[j] - b * a_frame.right[j];
				}
			} else if (a_alignedQuads) {
				AlignedAxes(a_slot, a_particle, a_frame, a_x, a_y);
			} else {
				for (int j = 0; j < 3; ++j) {
					a_x[j] = a_frame.plainX[j] * a_particle.size;
					a_y[j] = a_frame.plainY[j] * a_particle.size;
				}
			}
		}

		// Corners are relative to the model bound's centre, which the placement carries.
		void WriteQuad(const Quads& a_slot, const Particle& a_particle, const float (&a_x)[3], const float (&a_y)[3], float a_colour, float* a_out)
		{
			const auto& p = a_particle.position;
			const float centre[3]{ p[0] - a_slot.modelCentre[0], p[1] - a_slot.modelCentre[1], p[2] - a_slot.modelCentre[2] };
			const float signs[4][2]{ { -1.0f, 0.0f }, { 0.0f, -1.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };  // v0 -X, v1 -Y, v2 +X, v3 +Y
			for (int c = 0; c < 4; ++c) {
				for (int j = 0; j < 3; ++j)
					a_out[c * 4 + j] = signs[c][0] != 0.0f ? centre[j] + signs[c][0] * a_x[j] : centre[j] + signs[c][1] * a_y[j];
				a_out[c * 4 + 3] = a_colour;
			}
			std::copy_n(a_particle.rect, 4, a_out + 16);
		}

		// The bound's centre goes into the translation, as BSEffectShader::SetupGeometry does for particles (AE 107527).
		void Place(const System& a_system, Api::PaletteRowsWrite& a_write)
		{
			const auto& r = a_system.world.rotate.entry;
			const float scale = a_system.world.scale;
			const float t[3]{ a_system.world.translate.x, a_system.world.translate.y, a_system.world.translate.z };
			const auto& c = a_system.modelCentre;
			for (int row = 0; row < 3; ++row) {
				a_write.world[row * 4 + 0] = r[row][0] * scale;
				a_write.world[row * 4 + 1] = r[row][1] * scale;
				a_write.world[row * 4 + 2] = r[row][2] * scale;
				a_write.world[row * 4 + 3] = (r[row][0] * c[0] + r[row][1] * c[1] + r[row][2] * c[2]) * scale + t[row];
			}
			std::copy_n(a_system.worldBound, 4, a_write.bound);
			a_write.placed = true;
			// The bound's centre, which the quads are relative to, is no part of the system's motion.
			a_write.blends = !a_system.worldSpace;
		}

		/** @brief The quads written. */
		std::uint32_t ExpandSlot(const Quads& a_slot, std::vector<std::uint16_t>& a_order, std::vector<float>& a_depth, const Camera& a_camera,
			std::uint32_t a_quads, float* a_rows)
		{
			const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(a_slot.particles.size()), a_quads);
			const auto& r = a_slot.world.rotate.entry;
			const float scale = a_slot.world.scale;
			const float t[3]{ a_slot.world.translate.x, a_slot.world.translate.y, a_slot.world.translate.z };
			QuadFrame frame;
			FrameOf(a_slot, a_camera, frame);
			OrderBackToFront(a_order, a_depth, a_slot, a_camera, count);
			const bool alignedQuads = !a_slot.rotations && (a_slot.alignVelocity || a_slot.speedAspect);
			for (std::uint32_t k = 0; k < count; ++k) {
				const auto& particle = a_slot.particles[a_order[k]];
				const auto& p = particle.position;
				const float world[3]{ (p[0] * r[0][0] + p[1] * r[0][1] + p[2] * r[0][2]) * scale + t[0], (p[0] * r[1][0] + p[1] * r[1][1] + p[2] * r[1][2]) * scale + t[1],
					(p[0] * r[2][0] + p[1] * r[2][1] + p[2] * r[2][2]) * scale + t[2] };
				const float fade = DistanceFade(a_slot.fadeDistances, a_camera.eye, world);
				const float colour = std::bit_cast<float>(PackColour(particle.colour, fade));
				float x[3], y[3];
				QuadAxes(a_slot, particle, fade, alignedQuads, frame, x, y);
				WriteQuad(a_slot, particle, x, y, colour, a_rows + std::size_t(k) * kRowsPerParticle * 4);
			}
			std::fill(a_rows + std::size_t(count) * kRowsPerParticle * 4, a_rows + std::size_t(a_quads) * kRowsPerParticle * 4, 0.0f);
			return count;
		}
	}

	void CopyStrips(Api::PaletteRowsWrite& a_write)
	{
		const auto* strips = stripSnapshots.Take(*static_cast<StripSnapshots::Record*>(a_write.state));
		const std::size_t floats = std::size_t(a_write.rows) * 4;
		// A block smaller than the snapshot belongs to a record the walk is about to write again.
		const std::size_t used = strips && strips->rows.size() <= floats ? strips->rows.size() : 0;
		if (used)
			std::copy_n(strips->rows.data(), used, a_write.palette);
		std::fill(a_write.palette + used, a_write.palette + floats, 0.0f);
		if (strips)
			Place(*strips, a_write);
	}

	void Hold(Api::PaletteRowsWrite& a_write)
	{
		auto& record = *static_cast<QuadSnapshots::Record*>(a_write.state);
		const auto* quads = quadSnapshots.Take(record);
		if (!quads)
			return;
		// The writer reuses the slot once the reader gives it back, so the renders expand a copy of their own.
		auto& held = record.reader;
		if (held.taken != record.taken || held.blends != a_write.firstPerson) {
			auto copy = std::make_shared<Quads>(*quads);
			if (a_write.firstPerson && !quads->worldSpace)
				std::ranges::fill(copy->modelCentre, 0.0f);
			held = { std::move(copy), record.taken, a_write.firstPerson };
		}
		Place(*held.copy, a_write);
		a_write.held = held.copy;
	}

	std::uint32_t ExpandHeld(const void* a_held, const Camera& a_camera, std::uint32_t a_quads, std::uint32_t a_liveQuads, float* a_rows)
	{
		const std::uint32_t live = std::min(a_liveQuads, a_quads);
		const auto* slot = static_cast<const Quads*>(a_held);
		if (!slot || !a_camera.valid) {
			std::fill_n(a_rows, std::size_t(live) * kRowsPerParticle * 4, 0.0f);
			return 0;
		}
		thread_local std::vector<std::uint16_t> order;
		thread_local std::vector<float> depth;
		// Zeroes only the quads that held some before.
		const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(slot->particles.size()), a_quads);
		ExpandSlot(*slot, order, depth, a_camera, std::max(count, live), a_rows);
		return count;
	}

	std::uint32_t ExpandNow(const RE::NiParticleSystem& a_system, const Camera& a_camera, std::uint32_t a_quads, float* a_rows)
	{
		Quads slot;
		Fill(a_system, slot);
		std::vector<std::uint16_t> order;
		std::vector<float> depth;
		return ExpandSlot(slot, order, depth, a_camera, a_quads, a_rows);
	}

	std::vector<float> StripsNow(const RE::NiParticleSystem& a_system)
	{
		Strips slot;
		Fill(a_system, slot);
		return std::move(slot.rows);
	}

	namespace
	{
		[[maybe_unused]] const bool g_particlesHolders = RegisterSnapshotHolders<quadSnapshots>("DCLF.Particles.Records", "DCLF.Particles.Retired") &&
		                                                 RegisterSnapshotHolders<stripSnapshots>("DCLF.Strips.Records", "DCLF.Strips.Retired");
	}
}
