// The CPU cull's paraboloid and portal AVX-512 kernels, sixteen lanes at a time. Compiled with /arch:AVX512 without the game's PCH, and used only where the CPU supports F and BW.

// The wider set brings FMA with it, whose results differ from a multiply and an add. Ahead of CullSimd.h, whose scalar lane needs it too.
#pragma clang fp contract(off)

#include "SceneRenderer/Render/Direct/CullSimd.h"

#include <cstring>
#include <immintrin.h>

namespace SceneRenderer::Direct::Simd
{
	void ParabolicAvx512(const Spheres& a_spheres, std::uint32_t a_count, const float* a_sphere, const float* a_plane, std::uint32_t a_flags, const std::uint64_t* a_dead,
		std::uint8_t* a_pass)
	{
		const __m512 sx = _mm512_set1_ps(a_sphere[0]), sy = _mm512_set1_ps(a_sphere[1]), sz = _mm512_set1_ps(a_sphere[2]), sr = _mm512_set1_ps(a_sphere[3]);
		const __m512 px = _mm512_set1_ps(a_plane[0]), py = _mm512_set1_ps(a_plane[1]), pz = _mm512_set1_ps(a_plane[2]), pw = _mm512_set1_ps(a_plane[3]);
		const __m512 zero = _mm512_setzero_ps();
		const __m128i one = _mm_set1_epi8(1);
		const bool back = (a_flags & kParabolicBack) != 0, both = (a_flags & kParabolicBothSides) != 0;
		std::uint32_t i = 0;
		for (; i + 16 <= a_count; i += 16) {
			const __m512 x = _mm512_loadu_ps(a_spheres.x + i), y = _mm512_loadu_ps(a_spheres.y + i), z = _mm512_loadu_ps(a_spheres.z + i);
			const __m512 r = _mm512_loadu_ps(a_spheres.r + i);
			const __m512 dx = _mm512_sub_ps(x, sx), dy = _mm512_sub_ps(y, sy), dz = _mm512_sub_ps(z, sz);
			const __m512 reach = _mm512_sub_ps(_mm512_sub_ps(_mm512_sqrt_ps(_mm512_add_ps(_mm512_add_ps(_mm512_mul_ps(dx, dx), _mm512_mul_ps(dy, dy)), _mm512_mul_ps(dz, dz))), r), sr);
			const __mmask16 meets = _mm512_cmp_ps_mask(reach, zero, _CMP_LT_OQ);
			const __m512 side = _mm512_sub_ps(_mm512_add_ps(_mm512_add_ps(_mm512_mul_ps(y, py), _mm512_mul_ps(x, px)), _mm512_mul_ps(z, pz)), pw);
			const __mmask16 straddles = _mm512_cmp_ps_mask(_mm512_sub_ps(side, r), zero, _CMP_LT_OQ);
			const __mmask16 front = _mm512_cmp_ps_mask(side, zero, _CMP_GT_OQ);
			__mmask16 keep = meets & (back ? (both ? static_cast<__mmask16>(straddles | ~front) : static_cast<__mmask16>(0)) : static_cast<__mmask16>(straddles | front));
			keep |= _mm512_cmp_ps_mask(r, zero, _CMP_LT_OQ);
			if (a_dead)
				keep &= static_cast<__mmask16>(~(a_dead[i >> 6] >> (i & 63)));
			_mm_storeu_si128(reinterpret_cast<__m128i*>(a_pass + i), _mm_maskz_mov_epi8(keep, one));
		}
		for (; i < a_count; ++i) {
			const bool dead = a_dead && ((a_dead[i >> 6] >> (i & 63)) & 1u);
			a_pass[i] = !dead && ParabolicKept(a_spheres.x[i], a_spheres.y[i], a_spheres.z[i], a_spheres.r[i], a_sphere, a_plane, a_flags) ? 1u : 0u;
		}
	}

	void PlaneChunksAvx512(const std::uint32_t* a_set, std::uint32_t a_kind, const float* a_x, const float* a_y, const float* a_z, const float* a_r,
		const std::uint16_t* a_lanes, std::uint16_t* a_pass, std::uint32_t a_chunks)
	{
		std::uint32_t mask;
		std::memcpy(&mask, a_set + 24, 4);
		__m512 nx[6], ny[6], nz[6], d0[6];
		std::uint32_t planes = 0;
		for (std::uint32_t rest = mask & 0x3Fu; rest; rest &= rest - 1, ++planes) {
			float n[4];
			std::memcpy(n, a_set + std::size_t(_tzcnt_u32(rest)) * 4, 16);
			nx[planes] = _mm512_set1_ps(n[0]), ny[planes] = _mm512_set1_ps(n[1]), nz[planes] = _mm512_set1_ps(n[2]), d0[planes] = _mm512_set1_ps(n[3]);
		}
		for (std::uint32_t c = 0; c < a_chunks; ++c) {
			const auto lanes = static_cast<__mmask16>(a_lanes[c]);
			if (!lanes) {
				a_pass[c] = 0;
				continue;
			}
			const __m512 x = _mm512_loadu_ps(a_x + 16 * c), y = _mm512_loadu_ps(a_y + 16 * c), z = _mm512_loadu_ps(a_z + 16 * c), r = _mm512_loadu_ps(a_r + 16 * c);
			const __m512 minusR = _mm512_sub_ps(_mm512_setzero_ps(), r);
			__mmask16 outside = 0, notContained = 0;
			for (std::uint32_t p = 0; p < planes; ++p) {
				const __m512 d = _mm512_sub_ps(_mm512_add_ps(_mm512_add_ps(_mm512_mul_ps(ny[p], y), _mm512_mul_ps(nx[p], x)), _mm512_mul_ps(z, nz[p])), d0[p]);
				const __mmask16 behind = _mm512_cmp_ps_mask(d, minusR, _CMP_LE_OQ);
				outside |= behind;
				notContained |= behind | _mm512_cmp_ps_mask(d, r, _CMP_LT_OQ);
			}
			a_pass[c] = static_cast<std::uint16_t>((a_kind == 7u ? static_cast<__mmask16>(~outside) : notContained) & lanes);
		}
	}
}
