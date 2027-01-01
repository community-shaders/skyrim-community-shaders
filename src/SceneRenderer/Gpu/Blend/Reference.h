#pragma once

// The blend one matrix at a time: the reference the kernels (Kernels.h) match bit for bit, and the redo of the matrices they leave out.
// Built for the baseline instruction set, without FMA.

#include "SceneRenderer/Gpu/Blend/Kernels.h"

namespace SceneRenderer::Blend
{
	/**
	 * @brief A longer step between two samples (a teleport, a SetPosition) draws the newest unblended. Rotation never breaks: one body's parts
	 * turn by different amounts (a robe's skirt bones pass 75 degrees in an update at high speed), and a break in one skin would draw it a
	 * sample ahead of the skins beside it. Nor does scale: a plugin that hides a bone shrinks it to almost nothing and back.
	 */
	inline constexpr float kJump = 1024.0f;
	/** @brief Past this change of a unit rotation's element (about 75 degrees) an element-wise blend bends the part visibly, so it is slerped. */
	inline constexpr float kSlerpTurn = 1.2f;

	/**
	 * @brief Lerps two 3x4 matrices (row-major, translation in w), then gives each rotation row the lerp of the two rows' lengths, so a turn
	 * doesn't shrink the part (60 degrees would shrink it by an eighth). A turn past kSlerpTurn slerps the rotation.
	 *
	 * With a_pivot, in the matrices' own space, the turn and scale are about it. A palette row's is its bone's origin in skin space: about the
	 * skin's origin a finger a metre away would swing off its path and stretch, and two skins would put a shared bone in different places.
	 */
	void LerpMatrix(const float* a_a, const float* a_b, float a_alpha, float* a_out, const float* a_pivot = nullptr);

	/** @brief Into the camera's space, R^T (m - e), and back. */
	void ToCamera(const Camera& a_camera, const float* a_m, float* a_out);
	void FromCamera(const Camera& a_camera, const float* a_m, float* a_out);
	void PointToCamera(const Camera& a_camera, const float* a_p, float* a_out);
	void PointFromCamera(const Camera& a_camera, const float* a_p, float* a_out);

	/** @brief a_yaw radians, positive to the right as a camera's heading, about the vertical axis through (a_x, a_y). */
	Heading HeadingOf(float a_yaw, float a_x, float a_y);
	void TurnMatrix(const Heading& a_turn, float* a_m);
	void TurnPoint(const Heading& a_turn, float* a_p);

	/** @brief A translation step past kJump. */
	bool Discontinuous(const float* a_a, const float* a_b);

	/** @brief An object row's blended floats: its 3x4 world, bound and sun entry (the root's sphere the sun cascades' caster test reads). */
	inline constexpr std::uint32_t kRowBlendWidth = 20;
	/** @brief Bound and sun entry take lerped centres and the larger radius. A row with a hidden bound keeps a_b's. */
	void BlendRow(const float* a_a, const float* a_b, float a_alpha, float (&a_out)[kRowBlendWidth]);
	/** @brief a_row's old world becomes its previous world. True when any bit changed. */
	bool PutRow(const float (&a_value)[kRowBlendWidth], float* a_row);
}
