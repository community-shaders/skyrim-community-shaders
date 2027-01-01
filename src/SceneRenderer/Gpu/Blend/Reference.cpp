#include "SceneRenderer/Gpu/Blend/Reference.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace SceneRenderer::Blend
{
	namespace
	{
		/** @brief (x, y, z, w), of a row-major matrix with rows of unit length. */
		void QuaternionOf(const float (&a_m)[9], float (&a_q)[4])
		{
			const float trace = a_m[0] + a_m[4] + a_m[8];
			if (trace > 0.0f) {
				const float s = std::sqrt(trace + 1.0f) * 2.0f;
				a_q[3] = 0.25f * s;
				a_q[0] = (a_m[7] - a_m[5]) / s;
				a_q[1] = (a_m[2] - a_m[6]) / s;
				a_q[2] = (a_m[3] - a_m[1]) / s;
			} else if (a_m[0] > a_m[4] && a_m[0] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[0] - a_m[4] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[7] - a_m[5]) / s;
				a_q[0] = 0.25f * s;
				a_q[1] = (a_m[1] + a_m[3]) / s;
				a_q[2] = (a_m[2] + a_m[6]) / s;
			} else if (a_m[4] > a_m[8]) {
				const float s = std::sqrt(1.0f + a_m[4] - a_m[0] - a_m[8]) * 2.0f;
				a_q[3] = (a_m[2] - a_m[6]) / s;
				a_q[0] = (a_m[1] + a_m[3]) / s;
				a_q[1] = 0.25f * s;
				a_q[2] = (a_m[5] + a_m[7]) / s;
			} else {
				const float s = std::sqrt(1.0f + a_m[8] - a_m[0] - a_m[4]) * 2.0f;
				a_q[3] = (a_m[3] - a_m[1]) / s;
				a_q[0] = (a_m[2] + a_m[6]) / s;
				a_q[1] = (a_m[5] + a_m[7]) / s;
				a_q[2] = 0.25f * s;
			}
		}

		/** @brief Row-major. */
		void RotationOf(const float (&a_q)[4], float (&a_m)[9])
		{
			const float x = a_q[0], y = a_q[1], z = a_q[2], w = a_q[3];
			a_m[0] = 1.0f - 2.0f * (y * y + z * z);
			a_m[1] = 2.0f * (x * y - z * w);
			a_m[2] = 2.0f * (x * z + y * w);
			a_m[3] = 2.0f * (x * y + z * w);
			a_m[4] = 1.0f - 2.0f * (x * x + z * z);
			a_m[5] = 2.0f * (y * z - x * w);
			a_m[6] = 2.0f * (x * z - y * w);
			a_m[7] = 2.0f * (y * z + x * w);
			a_m[8] = 1.0f - 2.0f * (x * x + y * y);
		}

		/** @brief Returns whether any bit changed. */
		bool Put(const float* a_from, float* a_to, std::size_t a_count)
		{
			const bool changed = std::memcmp(a_to, a_from, a_count * sizeof(float)) != 0;
			std::memcpy(a_to, a_from, a_count * sizeof(float));
			return changed;
		}
	}

	void LerpMatrix(const float* a_a, const float* a_b, float a_alpha, float* a_out, const float* a_pivot)
	{
		// The pivot's images, lerped. They give the translation once the 3x3 part is known.
		float at[3];
		for (int row = 0; row < 3; ++row) {
			const float* ra = a_a + row * 4;
			const float* rb = a_b + row * 4;
			if (a_pivot) {
				const float pa = ra[0] * a_pivot[0] + ra[1] * a_pivot[1] + ra[2] * a_pivot[2] + ra[3];
				const float pb = rb[0] * a_pivot[0] + rb[1] * a_pivot[1] + rb[2] * a_pivot[2] + rb[3];
				at[row] = pa + (pb - pa) * a_alpha;
			} else
				at[row] = ra[3] + (rb[3] - ra[3]) * a_alpha;
		}
		const auto place = [&] {
			for (int row = 0; row < 3; ++row) {
				float* r = a_out + row * 4;
				r[3] = a_pivot ? at[row] - (r[0] * a_pivot[0] + r[1] * a_pivot[1] + r[2] * a_pivot[2]) : at[row];
			}
		};
		float la[3], lb[3], ua[9], ub[9];
		float turn = 0.0f;
		bool unit = true;
		for (int row = 0; row < 3; ++row) {
			const float* ra = a_a + row * 4;
			const float* rb = a_b + row * 4;
			la[row] = std::sqrt(ra[0] * ra[0] + ra[1] * ra[1] + ra[2] * ra[2]);
			lb[row] = std::sqrt(rb[0] * rb[0] + rb[1] * rb[1] + rb[2] * rb[2]);
			if (la[row] <= 1e-6f || lb[row] <= 1e-6f) {
				unit = false;
				continue;
			}
			for (int k = 0; k < 3; ++k) {
				ua[row * 3 + k] = ra[k] / la[row];
				ub[row * 3 + k] = rb[k] / lb[row];
				turn = (std::max)(turn, std::abs(ub[row * 3 + k] - ua[row * 3 + k]));
			}
		}
		const auto det = [](const float (&m)[9]) {
			return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
		};
		// A matrix scaled to nothing or mirrored has no rotation to slerp.
		if (unit && turn > kSlerpTurn && det(ua) > 0.0f && det(ub) > 0.0f) {
			float qa[4], qb[4], q[4], rotation[9];
			QuaternionOf(ua, qa);
			QuaternionOf(ub, qb);
			float cosine = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
			if (cosine < 0.0f) {
				cosine = -cosine;
				for (auto& v : qb)
					v = -v;
			}
			float wa = 1.0f - a_alpha, wb = a_alpha;
			if (cosine < 0.9995f) {
				const float angle = std::acos((std::min)(cosine, 1.0f));
				const float sine = std::sin(angle);
				wa = std::sin((1.0f - a_alpha) * angle) / sine;
				wb = std::sin(a_alpha * angle) / sine;
			}
			float length = 0.0f;
			for (int k = 0; k < 4; ++k) {
				q[k] = wa * qa[k] + wb * qb[k];
				length += q[k] * q[k];
			}
			length = std::sqrt(length);
			for (auto& v : q)
				v /= length;
			RotationOf(q, rotation);
			for (int row = 0; row < 3; ++row) {
				const float l = la[row] + (lb[row] - la[row]) * a_alpha;
				for (int k = 0; k < 3; ++k)
					a_out[row * 4 + k] = rotation[row * 3 + k] * l;
			}
			place();
			return;
		}
		for (int k = 0; k < 12; ++k)
			a_out[k] = a_a[k] + (a_b[k] - a_a[k]) * a_alpha;
		for (int row = 0; row < 3; ++row) {
			float* r = a_out + row * 4;
			const float l = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
			if (l > 1e-6f) {
				const float scale = (la[row] + (lb[row] - la[row]) * a_alpha) / l;
				r[0] *= scale;
				r[1] *= scale;
				r[2] *= scale;
			}
		}
		place();
	}

	void ToCamera(const Camera& a_camera, const float* a_m, float* a_out)
	{
		const auto& r = a_camera.r;
		const float t[3]{ a_m[3] - a_camera.e[0], a_m[7] - a_camera.e[1], a_m[11] - a_camera.e[2] };
		for (int i = 0; i < 3; ++i) {
			for (int j = 0; j < 3; ++j)
				a_out[i * 4 + j] = r[0 * 3 + i] * a_m[0 * 4 + j] + r[1 * 3 + i] * a_m[1 * 4 + j] + r[2 * 3 + i] * a_m[2 * 4 + j];
			a_out[i * 4 + 3] = r[0 * 3 + i] * t[0] + r[1 * 3 + i] * t[1] + r[2 * 3 + i] * t[2];
		}
	}

	void FromCamera(const Camera& a_camera, const float* a_m, float* a_out)
	{
		const auto& r = a_camera.r;
		for (int i = 0; i < 3; ++i) {
			for (int j = 0; j < 3; ++j)
				a_out[i * 4 + j] = r[i * 3 + 0] * a_m[0 * 4 + j] + r[i * 3 + 1] * a_m[1 * 4 + j] + r[i * 3 + 2] * a_m[2 * 4 + j];
			a_out[i * 4 + 3] = r[i * 3 + 0] * a_m[3] + r[i * 3 + 1] * a_m[7] + r[i * 3 + 2] * a_m[11] + a_camera.e[i];
		}
	}

	void PointToCamera(const Camera& a_camera, const float* a_p, float* a_out)
	{
		const auto& r = a_camera.r;
		const float t[3]{ a_p[0] - a_camera.e[0], a_p[1] - a_camera.e[1], a_p[2] - a_camera.e[2] };
		for (int i = 0; i < 3; ++i)
			a_out[i] = r[0 * 3 + i] * t[0] + r[1 * 3 + i] * t[1] + r[2 * 3 + i] * t[2];
	}

	void PointFromCamera(const Camera& a_camera, const float* a_p, float* a_out)
	{
		const auto& r = a_camera.r;
		for (int i = 0; i < 3; ++i)
			a_out[i] = r[i * 3 + 0] * a_p[0] + r[i * 3 + 1] * a_p[1] + r[i * 3 + 2] * a_p[2] + a_camera.e[i];
	}

	Heading HeadingOf(float a_yaw, float a_x, float a_y)
	{
		return { std::cos(a_yaw), std::sin(a_yaw), a_x, a_y };
	}

	void TurnMatrix(const Heading& a_turn, float* a_m)
	{
		a_m[3] -= a_turn.px;
		a_m[7] -= a_turn.py;
		for (int k = 0; k < 4; ++k) {
			const float x = a_m[k], y = a_m[4 + k];
			a_m[k] = a_turn.c * x + a_turn.s * y;
			a_m[4 + k] = a_turn.c * y - a_turn.s * x;
		}
		a_m[3] += a_turn.px;
		a_m[7] += a_turn.py;
	}

	void TurnPoint(const Heading& a_turn, float* a_p)
	{
		const float x = a_p[0] - a_turn.px, y = a_p[1] - a_turn.py;
		a_p[0] = a_turn.c * x + a_turn.s * y + a_turn.px;
		a_p[1] = a_turn.c * y - a_turn.s * x + a_turn.py;
	}

	bool Discontinuous(const float* a_a, const float* a_b)
	{
		const float dx = a_b[3] - a_a[3], dy = a_b[7] - a_a[7], dz = a_b[11] - a_a[11];
		return dx * dx + dy * dy + dz * dz > kJump * kJump;
	}

	void BlendRow(const float* a_a, const float* a_b, float a_alpha, float (&a_out)[kRowBlendWidth])
	{
		LerpMatrix(a_a + kRowWorld, a_b + kRowWorld, a_alpha, a_out);
		for (const std::uint32_t sphere : { 0u, 4u }) {
			const float* a = a_a + kRowBound + sphere;
			const float* b = a_b + kRowBound + sphere;
			float* out = a_out + 12 + sphere;
			for (int k = 0; k < 3; ++k)
				out[k] = a[k] + (b[k] - a[k]) * a_alpha;
			out[3] = (std::max)(a[3], b[3]);
		}
		if (a_a[kRowBound + 3] == kHiddenRadius || a_b[kRowBound + 3] == kHiddenRadius)
			std::memcpy(a_out + 12, a_b + kRowBound, 4 * sizeof(float));
	}

	bool PutRow(const float (&a_value)[kRowBlendWidth], float* a_row)
	{
		bool changed = Put(a_row + kRowWorld, a_row + kRowPreviousWorld, 12);
		changed |= Put(a_value, a_row + kRowWorld, 12);
		changed |= Put(a_value + 12, a_row + kRowBound, 8);
		return changed;
	}
}
