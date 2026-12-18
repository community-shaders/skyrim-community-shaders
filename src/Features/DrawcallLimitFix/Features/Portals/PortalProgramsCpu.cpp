// PortalPrograms.hlsli on the CPU, word for word over the same encodings. Keep these functions in step with the shader.

#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"
#include "SceneRenderer/Render/Direct/CullSimd.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <atomic>
#include <bit>
#include <algorithm>
#include <vector>

#include <emmintrin.h>

namespace DCLF::Portals
{
	namespace
	{
		constexpr std::size_t kSetWords = kPortalSetBytes / 4, kHeaderWords = kPortalHeaderBytes / 4, kEntryWords = kPortalDirectoryBytes / 4,
							  kOpWords = kPortalOpBytes / 4;
		constexpr std::size_t kMaskWord = 24;  // a plane set's active mask (+96)
		constexpr std::size_t kStrictHeaderWords = kGateHeaderWords;
		constexpr std::size_t kContextEntryWords = 64 / 4;  // PortalContextAtlas.h's directory entry

		/** @brief The words at a span's offset, 0 past its end (a malformed stream then fails the walk's checks, never reads outside). */
		struct Words
		{
			std::span<const std::uint32_t> words;
			std::uint32_t operator[](std::size_t a_at) const { return a_at < words.size() ? words[a_at] : 0u; }
			float Float(std::size_t a_at) const { return std::bit_cast<float>((*this)[a_at]); }
		};

		/** @brief PortalDistance: y, then x, then z, less the constant. */
		float Distance(const Words& a_w, std::size_t a_plane, const float a_c[3])
		{
			return ((a_w.Float(a_plane + 1) * a_c[1] + a_w.Float(a_plane) * a_c[0]) + a_c[2] * a_w.Float(a_plane + 2)) - a_w.Float(a_plane + 3);
		}

		/** @brief PortalViewTest: outside when the bound is wholly behind an active view plane. */
		bool ViewTest(const Words& a_w, std::size_t a_base, const float a_c[3], float a_r)
		{
			const std::uint32_t mask = a_w[a_base + kMaskWord];
			for (std::uint32_t p = 0; p < 6; ++p)
				if ((mask & (1u << p)) && Distance(a_w, a_base + p * 4, a_c) <= -a_r)
					return false;
			return true;
		}

		/**
		 * @brief PortalPlaneSetTest. The verdict is an OR over the active planes, so stopping at the first deciding plane gives the
		 * same answer as the shader's fixed six-plane calculation.
		 */
		bool PlaneSetTest(const Words& a_w, std::size_t a_set, std::uint32_t a_kind, const float a_c[3], float a_r)
		{
			const std::uint32_t mask = a_w[a_set + kMaskWord];
			for (std::uint32_t rest = mask & 0x3Fu; rest; rest &= rest - 1) {
				const float d = Distance(a_w, a_set + std::size_t(std::countr_zero(rest)) * 4, a_c);
				if (a_kind == 7u ? d <= -a_r : (d <= -a_r || d < a_r))
					return a_kind != 7u;
			}
			return a_kind == 7u;
		}

		/** @brief PortalProgramRun's default (short-circuit) walk: a producer invariant failure never accepts a bound. */
		bool ProgramRun(const Words& a_w, std::size_t a_entry, std::size_t a_recordsBase, std::size_t a_setsBase, const float a_c[3], float a_r)
		{
			const std::uint32_t ops = a_w[a_entry + 1], sets = a_w[a_entry + 2];
			const std::size_t records = a_recordsBase + std::size_t(a_w[a_entry + 4]) * kOpWords;
			const std::size_t setBase = a_setsBase + std::size_t(a_w[a_entry + 5]) * kSetWords;
			std::uint32_t op = a_w[a_entry + 3];
			const std::uint32_t steps = a_w[a_entry + 7];
			for (std::uint32_t step = 0; step < steps; ++step) {
				if (op >= ops)
					return false;
				const std::size_t record = records + std::size_t(op) * kOpWords;
				const std::uint32_t kind = a_w[record];
				if (kind == 2u || kind == 3u)
					return kind == 2u;
				const std::uint32_t set = a_w[record + 1];
				if ((kind != 7u && kind != 8u) || set >= sets)
					return false;
				op = PlaneSetTest(a_w, setBase + std::size_t(set) * kSetWords, kind, a_c, a_r) ? a_w[record + 2] : a_w[record + 3];
			}
			return false;
		}

		/** @brief StrictProgramPass: Process1's compound test on a strict light's room program (no view planes). */
		bool StrictProgramPass(const Words& a_w, std::size_t a_base, std::uint32_t a_program, const float a_c[3], float a_r)
		{
			const std::uint32_t count = a_w[a_base + kSetWords];
			if (a_program >= count)
				return true;
			const std::size_t entry = a_base + kHeaderWords + std::size_t(a_program) * kEntryWords;
			if (a_w[entry + 1] == 0u)
				return true;
			const std::size_t recordsBase = a_base + kHeaderWords + std::size_t(count) * kEntryWords;
			const std::size_t setsBase = recordsBase + std::size_t(a_w[a_base + kSetWords + 1]) * kOpWords;
			return ProgramRun(a_w, entry, recordsBase, setsBase, a_c, a_r);
		}
	}

	int PortalTestCpuAt(std::span<const std::uint32_t> a_words, std::size_t a_baseWord, std::uint32_t a_program, const float a_centre[3], float a_radius,
		std::uint32_t a_nodeFlags)
	{
		const Words w{ a_words };
		const std::uint32_t count = w[a_baseWord + kSetWords];
		if (a_program == kPortalNoProgram || a_program >= count)
			return -1;
		const std::size_t entry = a_baseWord + kHeaderWords + std::size_t(a_program) * kEntryWords;
		const std::uint32_t flags = w[entry], ops = w[entry + 1], cullMode = w[entry + 6];
		const bool alwaysDraw = (a_nodeFlags >> 11) & 1u, preprocessed = (a_nodeFlags >> 12) & 1u, hidden = (a_nodeFlags >> 20) & 1u;
		if (a_radius == 0.0f && !alwaysDraw)
			return 0;
		// A room the walk did not reach is not culled into.
		if (a_program != 0u && !(flags & kPortalReached))
			return 0;
		if (cullMode == 2u)
			return 0;
		if (cullMode == 1u || alwaysDraw)
			return 1;
		if (preprocessed && cullMode != 4u)
			return hidden ? 0 : 1;
		const bool view = ViewTest(w, a_baseWord, a_centre, a_radius);
		if (cullMode == 3u || ops == 0u)
			return view ? 1 : 0;
		if (!(flags & kPortalSkipView) && !view)
			return 0;
		const std::size_t recordsBase = a_baseWord + kHeaderWords + std::size_t(count) * kEntryWords;
		const std::size_t setsBase = recordsBase + std::size_t(w[a_baseWord + kSetWords + 1]) * kOpWords;
		return ProgramRun(w, entry, recordsBase, setsBase, a_centre, a_radius) ? 1 : 0;
	}

	int PortalTestCpu(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags)
	{
		return PortalTestCpuAt(a_programs, 0, a_program, a_centre, a_radius, a_nodeFlags);
	}

	namespace
	{
		// The most bounds PlaneGroupSse carries.
		constexpr std::uint32_t kGroup = 32;

		/**
		 * @brief PortalPrograms' plane set test in SSE over up to 32 bounds, as a mask of a_lanes: eight vectors of four, a vector only
		 * while a bound of a_lanes is in it. Stops once every bound is decided. Keeps PortalDistance's order.
		 */
		std::uint32_t PlaneGroupSse(const std::uint32_t* a_set, std::uint32_t a_kind, const float* a_x, const float* a_y, const float* a_z, const float* a_r,
			std::uint32_t a_lanes)
		{
			std::uint32_t outside = 0, notContained = 0;
			for (std::uint32_t rest = a_set[kMaskWord] & 0x3Fu; rest; rest &= rest - 1) {
				const std::uint32_t* plane = a_set + std::size_t(std::countr_zero(rest)) * 4;
				const __m128 nx = _mm_set1_ps(std::bit_cast<float>(plane[0])), ny = _mm_set1_ps(std::bit_cast<float>(plane[1])),
							 nz = _mm_set1_ps(std::bit_cast<float>(plane[2])), d0 = _mm_set1_ps(std::bit_cast<float>(plane[3]));
				for (std::uint32_t v = 0; v < kGroup / 4; ++v) {
					if (!((a_lanes >> (4 * v)) & 0xFu))
						continue;
					const __m128 x = _mm_loadu_ps(a_x + 4 * v), y = _mm_loadu_ps(a_y + 4 * v), z = _mm_loadu_ps(a_z + 4 * v), r = _mm_loadu_ps(a_r + 4 * v);
					// PortalDistance: ((n.y * c.y + n.x * c.x) + c.z * n.z) - d, the shader's order.
					const __m128 d = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ny, y), _mm_mul_ps(nx, x)), _mm_mul_ps(z, nz)), d0);
					const auto behind = static_cast<std::uint32_t>(_mm_movemask_ps(_mm_cmple_ps(d, _mm_sub_ps(_mm_setzero_ps(), r))));
					outside |= behind << (4 * v);
					notContained |= (behind | static_cast<std::uint32_t>(_mm_movemask_ps(_mm_cmplt_ps(d, r)))) << (4 * v);
				}
				if (((a_kind == 7u ? outside : notContained) & a_lanes) == a_lanes)
					break;
			}
			// Kind 7 passes the bounds not outside; kind 8 those not contained (no active plane: none outside, none not contained).
			return (a_kind == 7u ? ~outside : notContained) & a_lanes;
		}

		/** @brief Simd::PlaneChunksFn in SSE: each chunk's PlaneGroupSse. */
		void PlaneChunksSse(const std::uint32_t* a_set, std::uint32_t a_kind, const float* a_x, const float* a_y, const float* a_z, const float* a_r,
			const std::uint16_t* a_lanes, std::uint16_t* a_pass, std::uint32_t a_chunks)
		{
			for (std::uint32_t c = 0; c < a_chunks; ++c)
				a_pass[c] = a_lanes[c] ? static_cast<std::uint16_t>(PlaneGroupSse(a_set, a_kind, a_x + 16 * c, a_y + 16 * c, a_z + 16 * c, a_r + 16 * c, a_lanes[c])) : 0u;
		}

		Direct::Simd::PlaneChunksFn PlaneChunksOf(Direct::Simd::Level a_level)
		{
			return a_level == Direct::Simd::Level::Avx512 ? &Direct::Simd::PlaneChunksAvx512 :
			       a_level == Direct::Simd::Level::Avx2   ? &Direct::Simd::PlaneChunksAvx2 :
			                                                &PlaneChunksSse;
		}

		/** @brief The batch test walked once over all a_count bounds, each operator over the 16-bound chunks routed to it. */
		void WalkOpMajor(const std::uint32_t* a_w, const std::uint32_t* a_records, const std::uint32_t* a_programSets, std::uint32_t a_sets, std::uint32_t a_ops,
			std::uint32_t a_first, std::uint32_t a_flags, bool a_viewOnly, Direct::Simd::PlaneChunksFn a_chunksTest, const float* a_x, const float* a_y, const float* a_z,
			const float* a_r, const std::uint16_t* a_lanes, std::uint32_t a_count, std::uint8_t* a_rejected)
		{
			const std::uint32_t chunks = (a_count + 15) / 16;
			thread_local std::vector<float> x, y, z, r;
			thread_local std::vector<std::uint16_t> live, inView, pass, routes;
			x.assign(std::size_t(chunks) * 16, 0.0f), y.assign(x.size(), 0.0f), z.assign(x.size(), 0.0f), r.assign(x.size(), 0.0f);
			live.assign(chunks, 0u), inView.assign(chunks, 0u), pass.resize(chunks);
			for (std::uint32_t k = 0; k < a_count; ++k) {
				const std::uint16_t i = a_lanes[k];
				x[k] = a_x[i], y[k] = a_y[i], z[k] = a_z[i], r[k] = a_r[i];
				if (r[k] != 0.0f)
					live[k / 16] |= static_cast<std::uint16_t>(1u << (k % 16));  // a zero radius: culled
			}
			a_chunksTest(a_w, 7u, x.data(), y.data(), z.data(), r.data(), live.data(), pass.data(), chunks);
			if (a_viewOnly) {
				inView.assign(pass.begin(), pass.end());
			} else if (a_first < a_ops) {
				// Zero between calls, because the walk clears each operator's masks as it takes them.
				if (routes.size() < std::size_t(a_ops) * chunks)
					routes.resize(std::size_t(a_ops) * chunks, 0u);
				std::uint16_t* firstRoute = routes.data() + std::size_t(a_first) * chunks;
				bool any = false;
				for (std::uint32_t c = 0; c < chunks; ++c) {
					firstRoute[c] = (a_flags & kPortalSkipView) ? live[c] : pass[c];
					any |= firstRoute[c] != 0;
				}
				for (std::uint32_t op = a_first; op < a_ops && any; ++op) {
					std::uint16_t* m = routes.data() + std::size_t(op) * chunks;
					bool reached = false;
					for (std::uint32_t c = 0; c < chunks && !reached; ++c)
						reached = m[c] != 0;
					if (!reached)
						continue;
					const std::uint32_t* record = a_records + std::size_t(op) * kOpWords;
					const std::uint32_t kind = record[0], set = record[1];
					if (kind == 2u)
						for (std::uint32_t c = 0; c < chunks; ++c)
							inView[c] |= m[c];
					if ((kind == 7u || kind == 8u) && set < a_sets) {
						a_chunksTest(a_programSets + std::size_t(set) * kSetWords, kind, x.data(), y.data(), z.data(), r.data(), m, pass.data(), chunks);
						std::uint16_t* passRoute = record[2] < a_ops ? routes.data() + std::size_t(record[2]) * chunks : nullptr;
						std::uint16_t* failRoute = record[3] < a_ops ? routes.data() + std::size_t(record[3]) * chunks : nullptr;
						for (std::uint32_t c = 0; c < chunks; ++c) {
							if (passRoute)
								passRoute[c] |= pass[c];
							if (failRoute)
								failRoute[c] |= static_cast<std::uint16_t>(m[c] & ~pass[c]);
						}
					}
					for (std::uint32_t c = 0; c < chunks; ++c)
						m[c] = 0;
				}
			}
			for (std::uint32_t k = 0; k < a_count; ++k)
				a_rejected[a_lanes[k]] = (inView[k / 16] >> (k % 16)) & 1u ? 0u : 1u;
		}
	}

	void PortalTestCpuBatch(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float* a_x, const float* a_y, const float* a_z, const float* a_r,
		const std::uint16_t* a_lanes, std::uint32_t a_count, std::uint8_t* a_rejected)
	{
		const std::uint32_t* w = a_programs.data();
		const std::uint32_t count = a_programs.size() > kSetWords ? w[kSetWords] : 0u;
		if (a_program == kPortalNoProgram || a_program >= count) {
			for (std::uint32_t k = 0; k < a_count; ++k)
				a_rejected[a_lanes[k]] = 1;  // -1
			return;
		}
		const std::size_t entry = kHeaderWords + std::size_t(a_program) * kEntryWords;
		const std::uint32_t flags = w[entry], ops = w[entry + 1], cullMode = w[entry + 6];
		const std::size_t recordsBase = kHeaderWords + std::size_t(count) * kEntryWords;
		const std::size_t setsBase = recordsBase + std::size_t(w[kSetWords + 1]) * kOpWords;
		const std::uint32_t sets = w[entry + 2], first = w[entry + 3];
		const std::uint32_t* records = w + recordsBase + std::size_t(w[entry + 4]) * kOpWords;
		const std::uint32_t* programSets = w + setsBase + std::size_t(w[entry + 5]) * kSetWords;
		int whole = -1;
		if (a_program != 0u && !(flags & kPortalReached))
			whole = 0;
		else if (cullMode == 2u)
			whole = 0;
		else if (cullMode == 1u)
			whole = 1;
		const bool viewOnly = cullMode == 3u || ops == 0u;
		if (whole < 0) {
			WalkOpMajor(w, records, programSets, sets, ops, first, flags, viewOnly, PlaneChunksOf(Direct::Simd::Supported()), a_x, a_y, a_z, a_r, a_lanes, a_count, a_rejected);
			return;
		}
		// The room decides every bound. A zero radius is culled.
		for (std::uint32_t k = 0; k < a_count; ++k) {
			const std::uint16_t i = a_lanes[k];
			a_rejected[i] = whole == 1 && a_r[i] != 0.0f ? 0u : 1u;
		}
	}

	bool StrictGateRejectsCpu(const Direct::StrictGates& a_gates, std::uint32_t a_context, std::uint32_t a_object, const float a_centre[3], float a_radius)
	{
		const Words gates{ a_gates.gates }, atlas{ a_gates.atlas };
		if (a_gates.gates.size() < kStrictHeaderWords || a_gates.atlas.size() < 4 || a_gates.objectGates.empty())
			return false;
		// A publication of another atlas, or a context it does not hold, gates nothing.
		const std::uint32_t gateCount = gates[0], contexts = gates[1];
		if (gates[2] != atlas[2] || gates[3] != atlas[3] || a_context >= contexts || a_context >= atlas[0] || gateCount == 0u)
			return false;
		std::uint32_t gate = a_object < a_gates.objectGates.size() ? a_gates.objectGates[a_object] : 0u;
		gate = gate < gateCount ? gate : 0u;
		const std::uint32_t verdict = gates[kStrictHeaderWords + std::size_t(gate) * contexts + a_context];
		if (verdict == kGateClosed)
			return true;
		if (verdict == kPortalNoProgram)
			return false;
		// ContextEntry::programsBase: absolute bytes into the atlas.
		const std::uint32_t baseBytes = atlas[4 + std::size_t(a_context) * kContextEntryWords + 6];
		return !StrictProgramPass(atlas, baseBytes / 4, verdict, a_centre, a_radius);
	}

	Direct::StrictGates StrictGatesOf(std::span<const std::uint32_t> a_gates, std::span<const std::uint32_t> a_atlas, std::span<const std::uint32_t> a_objectGates,
		std::shared_ptr<const void> a_hold)
	{
		return { a_gates, a_atlas, a_objectGates, &StrictGateRejectsCpu, std::move(a_hold) };
	}
}
