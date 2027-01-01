// The blend kernels' eight lanes, for the AVX and AVX2 files. It uses AVX alone.

#include "SceneRenderer/Gpu/Blend/KernelBody.h"

namespace SceneRenderer::Blend
{
	namespace
	{
		struct Octet
		{
			using F = __m256;
			using Mask = __m256;
			static constexpr u32 kWidth = 8;

			static __forceinline F Set(float a_v) { return _mm256_set1_ps(a_v); }
			static __forceinline F Load(const float* a_p) { return _mm256_load_ps(a_p); }
			static __forceinline void Store(float* a_p, F a_v) { _mm256_store_ps(a_p, a_v); }
			static __forceinline F LoadU(const float* a_p) { return _mm256_loadu_ps(a_p); }
			static __forceinline void StoreU(float* a_p, F a_v) { _mm256_storeu_ps(a_p, a_v); }
			static __forceinline F LoadMask(const std::uint32_t* a_p) { return _mm256_castsi256_ps(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a_p))); }
			static __forceinline F Add(F a_a, F a_b) { return _mm256_add_ps(a_a, a_b); }
			static __forceinline F Sub(F a_a, F a_b) { return _mm256_sub_ps(a_a, a_b); }
			static __forceinline F Mul(F a_a, F a_b) { return _mm256_mul_ps(a_a, a_b); }
			static __forceinline F Div(F a_a, F a_b) { return _mm256_div_ps(a_a, a_b); }
			static __forceinline F Sqrt(F a_a) { return _mm256_sqrt_ps(a_a); }
			static __forceinline F And(F a_a, F a_b) { return _mm256_and_ps(a_a, a_b); }
			static __forceinline F Or(F a_a, F a_b) { return _mm256_or_ps(a_a, a_b); }
			static __forceinline F Abs(F a_a) { return _mm256_andnot_ps(_mm256_set1_ps(-0.0f), a_a); }
			static __forceinline F Truncate(F a_a) { return _mm256_round_ps(a_a, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC); }
			static __forceinline Mask Greater(F a_a, F a_b) { return _mm256_cmp_ps(a_a, a_b, _CMP_GT_OQ); }
			static __forceinline Mask Equal(F a_a, F a_b) { return _mm256_cmp_ps(a_a, a_b, _CMP_EQ_OQ); }
			static __forceinline Mask NotAtLeast(F a_a, F a_b) { return _mm256_cmp_ps(a_a, a_b, _CMP_NGE_UQ); }
			static __forceinline F AtLeast(F a_a, F a_b) { return _mm256_cmp_ps(a_a, a_b, _CMP_GE_OQ); }
			static __forceinline Mask Differs(F a_a, F a_b)
			{
				// AVX has no integer compare this wide.
				return _mm256_insertf128_ps(_mm256_castps128_ps256(Quad::Differs(_mm256_castps256_ps128(a_a), _mm256_castps256_ps128(a_b))),
					Quad::Differs(_mm256_extractf128_ps(a_a, 1), _mm256_extractf128_ps(a_b, 1)), 1);
			}
			static __forceinline F Select(Mask a_mask, F a_a, F a_b) { return _mm256_blendv_ps(a_b, a_a, a_mask); }
			static __forceinline u32 Bits(Mask a_mask) { return static_cast<u32>(_mm256_movemask_ps(a_mask)); }
			static __forceinline u32 First(u32 a_n) { return (1u << a_n) - 1; }
			static __forceinline u32 Entries(Mask a_mask)
			{
				const u32 bits = Bits(a_mask);
				return ((bits & 0x0F) ? 1u : 0u) | ((bits & 0xF0) ? 2u : 0u);
			}
			static __forceinline F PickEntries(u32 a_entries, F a_a, F a_b)
			{
				if (!a_entries)
					return a_b;
				const F low = _mm256_blend_ps(a_b, a_a, 0x0F), high = _mm256_blend_ps(a_b, a_a, 0xF0);
				return a_entries == 3 ? a_a : a_entries == 1 ? low :
				                                               high;
			}

			/** @brief The 4x4 transpose of each half. */
			static __forceinline void Transpose(F (&a_m)[4])
			{
				const F t0 = _mm256_unpacklo_ps(a_m[0], a_m[1]), t1 = _mm256_unpacklo_ps(a_m[2], a_m[3]);
				const F t2 = _mm256_unpackhi_ps(a_m[0], a_m[1]), t3 = _mm256_unpackhi_ps(a_m[2], a_m[3]);
				a_m[0] = _mm256_shuffle_ps(t0, t1, 0x44);
				a_m[1] = _mm256_shuffle_ps(t0, t1, 0xEE);
				a_m[2] = _mm256_shuffle_ps(t2, t3, 0x44);
				a_m[3] = _mm256_shuffle_ps(t2, t3, 0xEE);
			}
			static __forceinline void LoadColumns(const float* const (&a_at)[kWidth], F (&a_out)[4])
			{
				for (u32 i = 0; i < 4; ++i)
					a_out[i] = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(a_at[i])), _mm_loadu_ps(a_at[i + 4]), 1);
				Transpose(a_out);
			}
			static __forceinline void StoreRows(const F (&a_columns)[4], __m128 (&a_out)[kWidth])
			{
				F m[4]{ a_columns[0], a_columns[1], a_columns[2], a_columns[3] };
				Transpose(m);
				for (u32 i = 0; i < 4; ++i) {
					a_out[i] = _mm256_castps256_ps128(m[i]);
					a_out[i + 4] = _mm256_extractf128_ps(m[i], 1);
				}
			}
		};
	}
}
