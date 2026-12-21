#pragma once

// The presentation blend one matrix at a time: the reference the kernels (Kernels.h) match bit for bit, and what redoes the matrices
// they leave out (a large turn, a hidden bound). Built for the baseline instruction set, without FMA.

#include "SceneRenderer/Gpu/Blend/Kernels.h"

namespace SceneRenderer::Blend
{
	/**
	 * @brief A step between two consecutive samples of one row or block longer than this (a teleport, a SetPosition) draws the newest
	 * sample unblended. Rotation never breaks: the parts of one body turn by different amounts in one update (a robe's skirt bones
	 * swing past 75 degrees in one update at high speed), and a break in one skin would draw it a sample ahead of the skins beside it. A
	 * change of scale is no break either: a plugin that hides a bone shrinks it to almost nothing and back.
	 */
	inline constexpr float kJump = 1024.0f;
	/**
	 * @brief Above this change of a unit rotation's element (about 75 degrees) an element-wise blend bends the part visibly, so the
	 * rotation is slerped instead.
	 */
	inline constexpr float kSlerpTurn = 1.2f;

	/**
	 * @brief Lerps two 3x4 matrices (row-major, translation in w) element-wise, then gives each rotation row the lerp of the two rows'
	 * lengths, so a turn between the samples does not shrink the part (a 60-degree step would shrink it by an eighth at the middle).
	 * A turn past kSlerpTurn slerps the rotation instead.
	 *
	 * With a_pivot (a point in the matrices' own space) the turn and the scale are about it: its image moves on the line between
	 * its two images. A palette row's pivot is its bone's origin in skin space, so the bone's world translation lerps and only
	 * vertices near the bone feel the row's turn. About the skin's origin instead, a finger a metre from it swings off its path
	 * and stretches, and two skins sharing a bone put it in different places.
	 */
	void LerpMatrix(const float* a_a, const float* a_b, float a_alpha, float* a_out, const float* a_pivot = nullptr);

	/** @brief a_m (3x4, row-major, translation in w) into the camera's space: R^T (m - e). */
	void ToCamera(const Camera& a_camera, const float* a_m, float* a_out);
	/** @brief The inverse of ToCamera: R m + e. */
	void FromCamera(const Camera& a_camera, const float* a_m, float* a_out);
	/** @brief A point into the camera's space and back. */
	void PointToCamera(const Camera& a_camera, const float* a_p, float* a_out);
	void PointFromCamera(const Camera& a_camera, const float* a_p, float* a_out);

	/** @brief A heading turn about a vertical axis: a_yaw radians (positive turns right, as a camera's heading) through (a_x, a_y). */
	Heading HeadingOf(float a_yaw, float a_x, float a_y);
	/** @brief Turns a 3x4 matrix (row-major, translation in w): its rotation and its translation about the axis. */
	void TurnMatrix(const Heading& a_turn, float* a_m);
	/** @brief Turns a point about the axis. */
	void TurnPoint(const Heading& a_turn, float* a_p);

	/** @brief Whether two 3x4 matrices are too far apart to blend: a translation jump. */
	bool Discontinuous(const float* a_a, const float* a_b);

	/** @brief An object row's blended floats: its 3x4 world, its bound and its sun entry (the root's sphere the sun cascades' caster test reads). */
	inline constexpr std::uint32_t kRowBlendWidth = 20;
	/**
	 * @brief Blends the rows a_a and a_b (BindlessPlacement): the world as LerpMatrix, and the bound and the sun entry with lerped centres and
	 * the larger radius. A hidden bound is never lerped: a row with one keeps a_b's.
	 */
	void BlendRow(const float* a_a, const float* a_b, float a_alpha, float (&a_out)[kRowBlendWidth]);
	/** @brief Draws a_value in a_row, whose old world becomes its previous world. True when any bit changed. */
	bool PutRow(const float (&a_value)[kRowBlendWidth], float* a_row);
}
