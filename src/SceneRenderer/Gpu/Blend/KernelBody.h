// The blend kernels' one body, a template on the vector type. Included only by the Kernels*.cpp files, each built for its own
// instruction set. Everything here has internal linkage and no standard library function is called: an inline function shared with
// another file could be linked from the copy built for a set the CPU lacks.

#include "SceneRenderer/Gpu/Blend/Kernels.h"

#include <cstddef>
#include <immintrin.h>

// A wider set brings FMA with it, whose results differ from a multiply and an add.
#pragma clang fp contract(off)

namespace SceneRenderer::Blend
{
	namespace
	{
		using u32 = std::uint32_t;

		constexpr u32 Least(u32 a_a, u32 a_b) { return a_a < a_b ? a_a : a_b; }

		/** @brief Four lanes, with SSE2 alone. Every level uses it for a transform list's last entries. */
		struct Quad
		{
			using F = __m128;
			using Mask = __m128;
			static constexpr u32 kWidth = 4;

			static __forceinline F Set(float a_v) { return _mm_set1_ps(a_v); }
			static __forceinline F Load(const float* a_p) { return _mm_load_ps(a_p); }
			static __forceinline void Store(float* a_p, F a_v) { _mm_store_ps(a_p, a_v); }
			static __forceinline F LoadU(const float* a_p) { return _mm_loadu_ps(a_p); }
			static __forceinline void StoreU(float* a_p, F a_v) { _mm_storeu_ps(a_p, a_v); }
			static __forceinline F LoadMask(const std::uint32_t* a_p) { return _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a_p))); }
			static __forceinline F Add(F a_a, F a_b) { return _mm_add_ps(a_a, a_b); }
			static __forceinline F Sub(F a_a, F a_b) { return _mm_sub_ps(a_a, a_b); }
			static __forceinline F Mul(F a_a, F a_b) { return _mm_mul_ps(a_a, a_b); }
			static __forceinline F Div(F a_a, F a_b) { return _mm_div_ps(a_a, a_b); }
			static __forceinline F Sqrt(F a_a) { return _mm_sqrt_ps(a_a); }
			static __forceinline F And(F a_a, F a_b) { return _mm_and_ps(a_a, a_b); }
			static __forceinline F Or(F a_a, F a_b) { return _mm_or_ps(a_a, a_b); }
			static __forceinline F Abs(F a_a) { return _mm_andnot_ps(_mm_set1_ps(-0.0f), a_a); }
			/** @brief Toward zero, with a_a's sign on a zero. Past 2^23 a float has no fraction and may not fit an integer. */
			static __forceinline F Truncate(F a_a)
			{
				const F small = _mm_cmplt_ps(Abs(a_a), _mm_set1_ps(8388608.0f));
				const F whole = _mm_or_ps(_mm_cvtepi32_ps(_mm_cvttps_epi32(a_a)), _mm_and_ps(a_a, _mm_set1_ps(-0.0f)));
				return Select(small, whole, a_a);
			}
			static __forceinline Mask Greater(F a_a, F a_b) { return _mm_cmpgt_ps(a_a, a_b); }
			static __forceinline Mask Equal(F a_a, F a_b) { return _mm_cmpeq_ps(a_a, a_b); }
			static __forceinline Mask NotAtLeast(F a_a, F a_b) { return _mm_cmpnge_ps(a_a, a_b); }
			static __forceinline F AtLeast(F a_a, F a_b) { return _mm_cmpge_ps(a_a, a_b); }
			static __forceinline Mask Differs(F a_a, F a_b)
			{
				return _mm_castsi128_ps(_mm_xor_si128(_mm_cmpeq_epi32(_mm_castps_si128(a_a), _mm_castps_si128(a_b)), _mm_set1_epi32(-1)));
			}
			/** @brief a_a where a_mask is set, else a_b. */
			static __forceinline F Select(Mask a_mask, F a_a, F a_b) { return _mm_or_ps(_mm_and_ps(a_mask, a_a), _mm_andnot_ps(a_mask, a_b)); }
			static __forceinline u32 Bits(Mask a_mask) { return static_cast<u32>(_mm_movemask_ps(a_mask)); }
			/** @brief The bits of the first a_n lanes. */
			static __forceinline u32 First(u32 a_n) { return (1u << a_n) - 1; }
			/** @brief A bit per four lanes with any of a_mask set. */
			static __forceinline u32 Entries(Mask a_mask) { return Bits(a_mask) != 0; }
			static __forceinline F PickEntries(u32 a_entries, F a_a, F a_b) { return a_entries ? a_a : a_b; }

			/** @brief A four-float row per lane, as a register per column. */
			static __forceinline void LoadColumns(const float* const (&a_at)[kWidth], F (&a_out)[4])
			{
				for (u32 i = 0; i < 4; ++i)
					a_out[i] = _mm_loadu_ps(a_at[i]);
				_MM_TRANSPOSE4_PS(a_out[0], a_out[1], a_out[2], a_out[3]);
			}
			static __forceinline void StoreRows(const F (&a_columns)[4], __m128 (&a_out)[kWidth])
			{
				for (u32 i = 0; i < 4; ++i)
					a_out[i] = a_columns[i];
				_MM_TRANSPOSE4_PS(a_out[0], a_out[1], a_out[2], a_out[3]);
			}
		};

		/** @brief a_from + (a_to - a_from) * a_alpha. */
		template <class V>
		__forceinline typename V::F Lerp(typename V::F a_from, typename V::F a_to, typename V::F a_alpha)
		{
			return V::Add(a_from, V::Mul(V::Sub(a_to, a_from), a_alpha));
		}

		/** @brief (a0 * b0 + a1 * b1) + a2 * b2. */
		template <class V>
		__forceinline typename V::F Dot(const typename V::F (&a_a)[3], const typename V::F (&a_b)[3])
		{
			return V::Add(V::Add(V::Mul(a_a[0], a_b[0]), V::Mul(a_a[1], a_b[1])), V::Mul(a_a[2], a_b[2]));
		}

		/** @brief Matrices in registers, a register per value: m[row][0..2] the 3x3 part, m[row][3] the translation. */
		template <class V>
		struct Matrices
		{
			typename V::F m[3][4];
		};

		/** @brief a_n rows of four floats, a_stride floats apart, as columns. Lanes past a_n repeat the last row. */
		template <class V>
		__forceinline void LoadRows(const float* a_first, u32 a_stride, u32 a_n, typename V::F (&a_out)[4])
		{
			const float* at[V::kWidth];
			for (u32 i = 0; i < V::kWidth; ++i)
				at[i] = a_first + std::size_t(Least(i, a_n - 1)) * a_stride;
			V::LoadColumns(at, a_out);
		}

		/** @brief R^T (m - e). */
		template <class V>
		__forceinline void ToCamera(const Camera& a_camera, Matrices<V>& a_m)
		{
			using F = typename V::F;
			const F t[3]{ V::Sub(a_m.m[0][3], V::Set(a_camera.e[0])), V::Sub(a_m.m[1][3], V::Set(a_camera.e[1])), V::Sub(a_m.m[2][3], V::Set(a_camera.e[2])) };
			Matrices<V> out;
			for (int i = 0; i < 3; ++i) {
				const F r[3]{ V::Set(a_camera.r[0 * 3 + i]), V::Set(a_camera.r[1 * 3 + i]), V::Set(a_camera.r[2 * 3 + i]) };
				for (int j = 0; j < 3; ++j) {
					const F column[3]{ a_m.m[0][j], a_m.m[1][j], a_m.m[2][j] };
					out.m[i][j] = Dot<V>(r, column);
				}
				out.m[i][3] = Dot<V>(r, t);
			}
			a_m = out;
		}

		/** @brief R m + e. */
		template <class V>
		__forceinline void FromCamera(const Camera& a_camera, Matrices<V>& a_m)
		{
			using F = typename V::F;
			Matrices<V> out;
			for (int i = 0; i < 3; ++i) {
				const F r[3]{ V::Set(a_camera.r[i * 3 + 0]), V::Set(a_camera.r[i * 3 + 1]), V::Set(a_camera.r[i * 3 + 2]) };
				for (int j = 0; j < 4; ++j) {
					const F column[3]{ a_m.m[0][j], a_m.m[1][j], a_m.m[2][j] };
					out.m[i][j] = Dot<V>(r, column);
				}
				out.m[i][3] = V::Add(out.m[i][3], V::Set(a_camera.e[i]));
			}
			a_m = out;
		}

		template <class V>
		__forceinline void Turn(const Heading& a_turn, Matrices<V>& a_m)
		{
			using F = typename V::F;
			const F c = V::Set(a_turn.c), s = V::Set(a_turn.s), px = V::Set(a_turn.px), py = V::Set(a_turn.py);
			a_m.m[0][3] = V::Sub(a_m.m[0][3], px);
			a_m.m[1][3] = V::Sub(a_m.m[1][3], py);
			for (int k = 0; k < 4; ++k) {
				const F x = a_m.m[0][k], y = a_m.m[1][k];
				a_m.m[0][k] = V::Add(V::Mul(c, x), V::Mul(s, y));
				a_m.m[1][k] = V::Sub(V::Mul(c, y), V::Mul(s, x));
			}
			a_m.m[0][3] = V::Add(a_m.m[0][3], px);
			a_m.m[1][3] = V::Add(a_m.m[1][3], py);
		}

		/** @brief Blends the 3x3 part: each row lerped, then given the lerp of the two rows' lengths. Returns the lanes that may need the slerp. */
		template <class V>
		__forceinline u32 BlendRotation(const typename V::F (&a_a)[3][3], const typename V::F (&a_b)[3][3], const typename V::F (&a_la)[3],
			const typename V::F (&a_lb)[3], typename V::F a_alpha, Matrices<V>& a_out)
		{
			using F = typename V::F;
			const F tiny = V::Set(1e-6f), mayTurn = V::Set(kMayTurn);
			u32 redo = 0;
			for (int row = 0; row < 3; ++row) {
				F r[3];
				for (int k = 0; k < 3; ++k)
					r[k] = Lerp<V>(a_a[row][k], a_b[row][k], a_alpha);
				const F l = V::Sqrt(Dot<V>(r, r));
				const F scale = V::Div(Lerp<V>(a_la[row], a_lb[row], a_alpha), l);
				const auto scaled = V::Greater(l, tiny);
				for (int k = 0; k < 3; ++k)
					a_out.m[row][k] = V::Select(scaled, V::Mul(r[k], scale), r[k]);
				redo |= V::Bits(V::NotAtLeast(Dot<V>(a_a[row], a_b[row]), V::Mul(mayTurn, V::Mul(a_la[row], a_lb[row]))));
			}
			return redo;
		}

		template <class V>
		void Prepare(const float* a_rows, u32 a_matrices, const float* a_pivots, const Camera* a_camera, MatrixGroup* a_out)
		{
			using F = typename V::F;
			const u32 lanes = GroupsOf(a_matrices) * kGroup;
			for (u32 at = 0; at < lanes; at += V::kWidth) {
				auto& group = a_out[at / kGroup];
				const u32 lane = at % kGroup;
				// The block's last matrix fills the group.
				const u32 first = Least(at, a_matrices - 1), n = Least(a_matrices - first, V::kWidth);
				Matrices<V> m;
				for (u32 row = 0; row < 3; ++row)
					LoadRows<V>(a_rows + std::size_t(first) * 12 + row * 4, 12, n, m.m[row]);
				if (a_camera)
					ToCamera<V>(*a_camera, m);
				F pivot[3]{ V::Set(0.0f), V::Set(0.0f), V::Set(0.0f) };
				if (a_pivots) {
					alignas(64) float p[3][V::kWidth];
					for (u32 i = 0; i < V::kWidth; ++i)
						for (u32 k = 0; k < 3; ++k)
							p[k][i] = a_pivots[std::size_t(first + Least(i, n - 1)) * 3 + k];
					for (u32 k = 0; k < 3; ++k)
						pivot[k] = V::Load(p[k]);
				}
				for (u32 row = 0; row < 3; ++row) {
					const F r[3]{ m.m[row][0], m.m[row][1], m.m[row][2] };
					for (u32 k = 0; k < 3; ++k)
						V::Store(group.rotation[row * 3 + k] + lane, r[k]);
					V::Store(group.image[row] + lane, a_pivots ? V::Add(Dot<V>(r, pivot), m.m[row][3]) : m.m[row][3]);
					V::Store(group.length[row] + lane, V::Sqrt(Dot<V>(r, r)));
					V::Store(group.pivot[row] + lane, pivot[row]);
					V::Store(group.translation[row] + lane, m.m[row][3]);
				}
			}
		}

		template <class V>
		bool Jumps(const MatrixGroup* a_a, const MatrixGroup* a_b, u32 a_matrices, float a_limit)
		{
			using F = typename V::F;
			const F limit = V::Set(a_limit * a_limit);
			for (u32 at = 0; at < a_matrices; at += V::kWidth) {
				const auto& a = a_a[at / kGroup];
				const auto& b = a_b[at / kGroup];
				const u32 lane = at % kGroup;
				F d[3];
				for (u32 k = 0; k < 3; ++k)
					d[k] = V::Sub(V::Load(b.translation[k] + lane), V::Load(a.translation[k] + lane));
				// The lanes past the block's end repeat its last matrix, so they never answer alone.
				if (V::Bits(V::Greater(Dot<V>(d, d), limit)))
					return true;
			}
			return false;
		}

		/** @brief Puts a_values in a_at, whose old bits go to a_old, and adds the bits that differ from both to a_differs. */
		__forceinline void Replace(__m128 a_values, float* a_at, float* a_old, __m128i& a_differs)
		{
			const __m128i held = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a_at));
			const __m128i old = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a_old));
			a_differs = _mm_or_si128(a_differs, _mm_or_si128(_mm_xor_si128(held, _mm_castps_si128(a_values)), _mm_xor_si128(held, old)));
			_mm_storeu_si128(reinterpret_cast<__m128i*>(a_old), held);
			_mm_storeu_ps(a_at, a_values);
		}
		__forceinline void Replace(__m128 a_values, float* a_at, __m128i& a_differs)
		{
			a_differs = _mm_or_si128(a_differs, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a_at)), _mm_castps_si128(a_values)));
			_mm_storeu_ps(a_at, a_values);
		}
		__forceinline bool Any(__m128i a_bits) { return _mm_movemask_epi8(_mm_cmpeq_epi32(a_bits, _mm_setzero_si128())) != 0xFFFF; }

		template <class V>
		bool Block(const BlockBlend& a_blend)
		{
			using F = typename V::F;
			const F alpha = V::Set(a_blend.alpha);
			for (u32 w = 0; w < (a_blend.matrices + 63) / 64; ++w)
				a_blend.redo[w] = 0;
			__m128i differs = _mm_setzero_si128();
			for (u32 at = 0; at < a_blend.matrices; at += V::kWidth) {
				const auto& gb = a_blend.b[at / kGroup];
				const u32 lane = at % kGroup, n = Least(a_blend.matrices - at, V::kWidth);
				F b[3][3];
				for (u32 row = 0; row < 3; ++row)
					for (u32 k = 0; k < 3; ++k)
						b[row][k] = V::Load(gb.rotation[row * 3 + k] + lane);
				Matrices<V> m;
				if (a_blend.a) {
					const auto& ga = a_blend.a[at / kGroup];
					F a[3][3], la[3], lb[3];
					for (u32 row = 0; row < 3; ++row) {
						for (u32 k = 0; k < 3; ++k)
							a[row][k] = V::Load(ga.rotation[row * 3 + k] + lane);
						la[row] = V::Load(ga.length[row] + lane);
						lb[row] = V::Load(gb.length[row] + lane);
					}
					const u32 redo = BlendRotation<V>(a, b, la, lb, alpha, m) & V::First(n);
					a_blend.redo[at / 64] |= std::uint64_t(redo) << (at % 64);
					for (u32 row = 0; row < 3; ++row) {
						m.m[row][3] = Lerp<V>(V::Load(ga.image[row] + lane), V::Load(gb.image[row] + lane), alpha);
						if (a_blend.pivots) {
							const F r[3]{ m.m[row][0], m.m[row][1], m.m[row][2] };
							const F pivot[3]{ V::Load(gb.pivot[0] + lane), V::Load(gb.pivot[1] + lane), V::Load(gb.pivot[2] + lane) };
							m.m[row][3] = V::Sub(m.m[row][3], Dot<V>(r, pivot));
						}
					}
				} else
					for (u32 row = 0; row < 3; ++row) {
						for (u32 k = 0; k < 3; ++k)
							m.m[row][k] = b[row][k];
						m.m[row][3] = V::Load(gb.translation[row] + lane);
					}
				if (a_blend.place)
					FromCamera<V>(*a_blend.place, m);
				if (a_blend.turn)
					Turn<V>(*a_blend.turn, m);
				for (u32 row = 0; row < 3; ++row) {
					__m128 rows[V::kWidth];
					V::StoreRows(m.m[row], rows);
					for (u32 i = 0; i < n; ++i) {
						const std::size_t offset = std::size_t(at + i) * 12 + row * 4;
						Replace(rows[i], a_blend.current + offset, a_blend.previous + offset, differs);
					}
				}
			}
			return Any(differs);
		}

		template <class V>
		RowResult Rows(const RowBatch& a_batch)
		{
			using F = typename V::F;
			RowResult result;
			const F hidden = V::Set(kHiddenRadius);
			for (u32 at = 0; at < a_batch.count; at += V::kWidth) {
				const u32 n = Least(a_batch.count - at, V::kWidth);
				const auto load = [&](const float* const* a_rows, u32 a_offset, F(&a_out)[4]) {
					const float* from[V::kWidth];
					for (u32 i = 0; i < V::kWidth; ++i)
						from[i] = a_rows[at + Least(i, n - 1)] + a_offset;
					V::LoadColumns(from, a_out);
				};
				// The lanes past the batch's end take any factor.
				const F alpha = V::Load(a_batch.alpha + at);
				F a[3][3], b[3][3], la[3], lb[3];
				Matrices<V> m;
				for (u32 row = 0; row < 3; ++row) {
					F ra[4], rb[4];
					load(a_batch.a, kRowWorld + row * 4, ra);
					load(a_batch.b, kRowWorld + row * 4, rb);
					for (u32 k = 0; k < 3; ++k) {
						a[row][k] = ra[k];
						b[row][k] = rb[k];
					}
					la[row] = V::Sqrt(Dot<V>(a[row], a[row]));
					lb[row] = V::Sqrt(Dot<V>(b[row], b[row]));
					m.m[row][3] = Lerp<V>(ra[3], rb[3], alpha);
				}
				u32 redo = BlendRotation<V>(a, b, la, lb, alpha, m);
				__m128 out[5][V::kWidth];
				for (u32 row = 0; row < 3; ++row)
					V::StoreRows(m.m[row], out[row]);
				for (u32 sphere = 0; sphere < 2; ++sphere) {
					F sa[4], sb[4], s[4];
					load(a_batch.a, kRowBound + sphere * 4, sa);
					load(a_batch.b, kRowBound + sphere * 4, sb);
					for (u32 k = 0; k < 3; ++k)
						s[k] = Lerp<V>(sa[k], sb[k], alpha);
					// b where it is larger, else a, as std::max(a, b).
					s[3] = V::Select(V::Greater(sb[3], sa[3]), sb[3], sa[3]);
					if (!sphere)
						redo |= V::Bits(V::Equal(sa[3], hidden)) | V::Bits(V::Equal(sb[3], hidden));
					V::StoreRows(s, out[3 + sphere]);
				}
				for (u32 i = 0; i < n; ++i) {
					float* row = a_batch.out[at + i];
					__m128i differs = _mm_setzero_si128();
					for (u32 r = 0; r < 3; ++r)
						Replace(out[r][i], row + kRowWorld + r * 4, row + kRowPreviousWorld + r * 4, differs);
					Replace(out[3][i], row + kRowBound, differs);
					Replace(out[4][i], row + kRowSunEntry, differs);
					result.changed |= u32(Any(differs)) << (at + i);
				}
				result.redo |= (redo & V::First(n)) << at;
			}
			return result;
		}

		/** @brief As many entries at a time as a register holds, then one at a time. */
		template <class V>
		std::uint32_t Transforms(const TransformBlend& a_blend)
		{
			constexpr u32 kEntries = V::kWidth / 4;
			for (u32 w = 0; w < (a_blend.entries + 63) / 64; ++w)
				a_blend.changed[w] = 0;
			u32 jumped = 0;
			u32 at = 0;
			const auto step = [&]<class W>(W) {
				using G = typename W::F;
				const G alpha = W::Set(a_blend.alpha), limit = W::Set(a_blend.jump), half = W::Set(0.5f), one = W::Set(1.0f), sign = W::Set(-0.0f);
				const std::size_t f = std::size_t(at) * 4;
				const G a = W::LoadU(a_blend.a + f), b = W::LoadU(a_blend.b + f);
				G d = W::Sub(b, a);
				// d - round(d), halves away from zero, where the value repeats.
				const G whole = W::Truncate(d);
				const G away = W::AtLeast(W::Abs(W::Sub(d, whole)), half);
				const G rounded = W::Add(whole, W::And(away, W::Or(one, W::And(d, sign))));
				d = W::Sub(d, W::And(W::LoadMask(a_blend.wraps + f), rounded));
				const u32 jumps = W::Entries(W::Greater(W::Abs(d), limit));
				const G blended = W::Add(a, W::Mul(d, alpha));
				const G value = W::PickEntries(jumps, b, blended);
				const u32 changed = W::Entries(W::Differs(value, W::LoadU(a_blend.values + f)));
				W::StoreU(a_blend.values + f, value);
				a_blend.changed[at / 64] |= std::uint64_t(changed) << (at % 64);
				for (u32 left = jumps; left; left &= left - 1)
					++jumped;
				at += W::kWidth / 4;
			};
			while (at + kEntries <= a_blend.entries)
				step(V{});
			while (at < a_blend.entries)
				step(Quad{});
			return jumped;
		}

		template <class V>
		constexpr Kernels TableOf()
		{
			return { &Prepare<V>, &Jumps<V>, &Block<V>, &Rows<V>, &Transforms<V> };
		}
	}
}
