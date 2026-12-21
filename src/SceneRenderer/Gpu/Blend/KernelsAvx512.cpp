// The blend kernels for AVX-512, sixteen lanes. Built with /arch:AVX512.

#include "SceneRenderer/Gpu/Blend/KernelBody.h"

namespace SceneRenderer::Blend
{
	namespace
	{
		struct Sixteen
		{
			using F = __m512;
			using Mask = __mmask16;
			static constexpr u32 kWidth = 16;

			static __forceinline F Set(float a_v) { return _mm512_set1_ps(a_v); }
			static __forceinline F Load(const float* a_p) { return _mm512_load_ps(a_p); }
			static __forceinline void Store(float* a_p, F a_v) { _mm512_store_ps(a_p, a_v); }
			static __forceinline F LoadU(const float* a_p) { return _mm512_loadu_ps(a_p); }
			static __forceinline void StoreU(float* a_p, F a_v) { _mm512_storeu_ps(a_p, a_v); }
			static __forceinline F LoadMask(const std::uint32_t* a_p) { return _mm512_castsi512_ps(_mm512_loadu_si512(a_p)); }
			static __forceinline F Add(F a_a, F a_b) { return _mm512_add_ps(a_a, a_b); }
			static __forceinline F Sub(F a_a, F a_b) { return _mm512_sub_ps(a_a, a_b); }
			static __forceinline F Mul(F a_a, F a_b) { return _mm512_mul_ps(a_a, a_b); }
			static __forceinline F Div(F a_a, F a_b) { return _mm512_div_ps(a_a, a_b); }
			static __forceinline F Sqrt(F a_a) { return _mm512_sqrt_ps(a_a); }
			static __forceinline F And(F a_a, F a_b) { return _mm512_castsi512_ps(_mm512_and_si512(_mm512_castps_si512(a_a), _mm512_castps_si512(a_b))); }
			static __forceinline F Or(F a_a, F a_b) { return _mm512_castsi512_ps(_mm512_or_si512(_mm512_castps_si512(a_a), _mm512_castps_si512(a_b))); }
			static __forceinline F Abs(F a_a) { return _mm512_abs_ps(a_a); }
			static __forceinline F Truncate(F a_a) { return _mm512_roundscale_ps(a_a, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC); }
			static __forceinline Mask Greater(F a_a, F a_b) { return _mm512_cmp_ps_mask(a_a, a_b, _CMP_GT_OQ); }
			static __forceinline Mask Equal(F a_a, F a_b) { return _mm512_cmp_ps_mask(a_a, a_b, _CMP_EQ_OQ); }
			static __forceinline Mask NotAtLeast(F a_a, F a_b) { return _mm512_cmp_ps_mask(a_a, a_b, _CMP_NGE_UQ); }
			static __forceinline F AtLeast(F a_a, F a_b) { return _mm512_castsi512_ps(_mm512_maskz_set1_epi32(_mm512_cmp_ps_mask(a_a, a_b, _CMP_GE_OQ), -1)); }
			static __forceinline Mask Differs(F a_a, F a_b) { return _mm512_cmpneq_epi32_mask(_mm512_castps_si512(a_a), _mm512_castps_si512(a_b)); }
			static __forceinline F Select(Mask a_mask, F a_a, F a_b) { return _mm512_mask_blend_ps(a_mask, a_b, a_a); }
			static __forceinline u32 Bits(Mask a_mask) { return a_mask; }
			static __forceinline u32 First(u32 a_n) { return (1u << a_n) - 1; }
			static __forceinline u32 Entries(Mask a_mask)
			{
				u32 any = a_mask | (u32(a_mask) >> 1);
				any = (any | (any >> 2)) & 0x1111;
				return (any | (any >> 3) | (any >> 6) | (any >> 9)) & 0xF;
			}
			static __forceinline F PickEntries(u32 a_entries, F a_a, F a_b)
			{
				if (!a_entries)
					return a_b;
				u32 lanes = 0;
				for (u32 e = 0; e < 4; ++e)
					lanes |= (a_entries >> e & 1) * (0xFu << (e * 4));
				return Select(static_cast<Mask>(lanes), a_a, a_b);
			}

			/** @brief The 4x4 transpose of each quarter. */
			static __forceinline void Transpose(F (&a_m)[4])
			{
				const F t0 = _mm512_unpacklo_ps(a_m[0], a_m[1]), t1 = _mm512_unpacklo_ps(a_m[2], a_m[3]);
				const F t2 = _mm512_unpackhi_ps(a_m[0], a_m[1]), t3 = _mm512_unpackhi_ps(a_m[2], a_m[3]);
				a_m[0] = _mm512_shuffle_ps(t0, t1, 0x44);
				a_m[1] = _mm512_shuffle_ps(t0, t1, 0xEE);
				a_m[2] = _mm512_shuffle_ps(t2, t3, 0x44);
				a_m[3] = _mm512_shuffle_ps(t2, t3, 0xEE);
			}
			static __forceinline void LoadColumns(const float* const (&a_at)[kWidth], F (&a_out)[4])
			{
				for (u32 i = 0; i < 4; ++i) {
					F row = _mm512_castps128_ps512(_mm_loadu_ps(a_at[i]));
					row = _mm512_insertf32x4(row, _mm_loadu_ps(a_at[i + 4]), 1);
					row = _mm512_insertf32x4(row, _mm_loadu_ps(a_at[i + 8]), 2);
					a_out[i] = _mm512_insertf32x4(row, _mm_loadu_ps(a_at[i + 12]), 3);
				}
				Transpose(a_out);
			}
			static __forceinline void StoreRows(const F (&a_columns)[4], __m128 (&a_out)[kWidth])
			{
				F m[4]{ a_columns[0], a_columns[1], a_columns[2], a_columns[3] };
				Transpose(m);
				for (u32 i = 0; i < 4; ++i) {
					a_out[i] = _mm512_castps512_ps128(m[i]);
					a_out[i + 4] = _mm512_extractf32x4_ps(m[i], 1);
					a_out[i + 8] = _mm512_extractf32x4_ps(m[i], 2);
					a_out[i + 12] = _mm512_extractf32x4_ps(m[i], 3);
				}
			}
		};
	}

	constinit const Kernels kAvx512 = TableOf<Sixteen>();
}
