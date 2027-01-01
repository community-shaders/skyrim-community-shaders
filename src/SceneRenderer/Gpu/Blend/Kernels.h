#pragma once

// The presentation blend's kernels. One template (KernelBody.h) is compiled once per instruction set, without the game's PCH, so this
// header uses plain types only. Every level gives the same bits as the reference (Reference.h): the same operation order, no FMA.

#include <ORGModuleServices/Cpu/SphereCull.h>

#include <cstdint>

namespace SceneRenderer::Blend
{
	/** @brief A group's matrices: the widest kernel's lanes. */
	inline constexpr std::uint32_t kGroup = 16;

	// Static: a copy built for AVX must not be linked into the baseline code.
	static constexpr std::uint32_t GroupsOf(std::uint32_t a_matrices) { return (a_matrices + kGroup - 1) / kGroup; }

	/**
	 * @brief Up to 16 matrices of one sample, a column per value. Made once per sample, so the blends, one per render, take no square roots or
	 * pivot products. Lanes past the block's end repeat its last matrix.
	 */
	struct alignas(64) MatrixGroup
	{
		float rotation[9][kGroup];  // row-major, rows as long as the matrix scales
		float image[3][kGroup];     // the pivot's image, or the translation without pivots
		float length[3][kGroup];    // the rotation's row lengths
		float pivot[3][kGroup];     // zero without
		float translation[3][kGroup];
	};

	/** @brief world = rotation x local + eye. */
	struct Camera
	{
		float r[9]{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };  // row-major
		float e[3]{};
	};

	/** @brief A turn about a vertical axis through (px, py). */
	struct Heading
	{
		float c = 1.0f, s = 0.0f, px = 0.0f, py = 0.0f;
	};

	/**
	 * @brief Rows may turn past kSlerpTurn when their dot product is under this times their lengths. Unit rows with an element 1.2 apart have
	 * a cosine under 0.28, and the margin is for rounding: the caller decides exactly.
	 */
	inline constexpr float kMayTurn = 0.3f;

	struct BlockBlend
	{
		const MatrixGroup* a = nullptr;  // null draws b as it is
		const MatrixGroup* b = nullptr;
		float alpha = 0.0f;
		std::uint32_t matrices = 0;
		bool pivots = false;
		const Camera* place = nullptr;  // the samples are in a camera's space: the result is placed by this one
		const Heading* turn = nullptr;  // then turned
		float* current = nullptr;       // in: what was drawn; out: the blend. 12 floats a matrix
		float* previous = nullptr;      // out: what current held
		std::uint64_t* redo = nullptr;  // out: a bit per matrix that may need the slerp and isn't final, 64 to a word
	};

	/** @brief kHiddenBoundRadius. */
	inline constexpr float kHiddenRadius = -1.0f;
	/** @brief In floats (BindlessPlacement). */
	inline constexpr std::uint32_t kRowWorld = 0, kRowPreviousWorld = 12, kRowBound = 24, kRowSunEntry = 28;

	struct RowBatch
	{
		const float* a[kGroup];
		const float* b[kGroup];
		float* out[kGroup];  // in: what was drawn; out: the blend, the old world as previous world
		alignas(64) float alpha[kGroup];
		std::uint32_t count = 0;
	};
	struct RowResult
	{
		std::uint32_t changed = 0;  // a bit per row that differs from what it held
		std::uint32_t redo = 0;     // a bit per row that isn't final: it may need the slerp, or its bound is hidden
	};

	/** @brief Four floats an entry, all with one factor. */
	struct TransformBlend
	{
		const float* a = nullptr;
		const float* b = nullptr;
		const std::uint32_t* wraps = nullptr;  // four masks an entry: all bits where the value repeats every whole unit
		float alpha = 0.0f;
		float jump = 0.0f;  // an entry with a step past this draws b
		std::uint32_t entries = 0;
		float* values = nullptr;           // in: what was drawn; out: the blend
		std::uint64_t* changed = nullptr;  // out: a bit per entry whose values changed, 64 to a word
	};

	struct Kernels
	{
		/** @brief 3x4 rows to columns, in a_camera's space if given. a_pivots: 3 floats a matrix, or null. */
		void (*prepare)(const float* a_rows, std::uint32_t a_matrices, const float* a_pivots, const Camera* a_camera, MatrixGroup* a_out);
		/** @brief Whether any translation steps further than a_limit. */
		bool (*jumps)(const MatrixGroup* a_a, const MatrixGroup* a_b, std::uint32_t a_matrices, float a_limit);
		/** @brief True when its current or previous rows changed. */
		bool (*block)(const BlockBlend& a_blend);
		RowResult (*rows)(const RowBatch& a_batch);
		/** @brief Returns how many entries jumped. */
		std::uint32_t (*transforms)(const TransformBlend& a_blend);
	};

	using Level = org::cpu::Level;
	extern const Kernels kSse, kAvx, kAvx512;

	inline const Kernels& Of(Level a_level)
	{
		switch (a_level) {
		case Level::Avx512:
			return kAvx512;
		case Level::Avx2:  // the eight-lane kernels need nothing past AVX
		case Level::Avx:
			return kAvx;
		default:
			return kSse;
		}
	}

	/** @brief The widest this CPU has, or the lower one CS_SIMD_LEVEL asks for. Any thread. */
	const Kernels& Active();
}
