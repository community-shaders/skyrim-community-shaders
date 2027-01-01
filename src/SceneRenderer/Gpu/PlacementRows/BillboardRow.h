#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer
{
	struct BindlessPlacement;

	/**
	 * @brief Rows for geometry under NiBillboardNodes, which the engine turns to whichever camera culls them (NiBillboardNode::OnVisible,
	 * AE 71063). DCLF samples what the turn starts from, and the frame values' upload turns it after the presentation blend, to the render's
	 * drawn camera. Shadows use the main camera's turn, since a light's cull turns none in the engine either.
	 */
	namespace PlacementRows
	{
		/** @brief userFlags (+0x128) & 7. */
		std::uint32_t BillboardFaceMode(const void* a_node);

		/** @brief As AE 71061 reads a camera: its rotation's columns are forward, up and right. */
		struct Viewer
		{
			RE::NiPoint3 forward, up, right, eye;

			static Viewer Of(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
			{
				const auto& r = a_rotation.entry;
				return { { r[0][0], r[1][0], r[2][0] }, { r[0][1], r[1][1], r[2][1] }, { r[0][2], r[1][2], r[2][2] }, a_eye };
			}
		};

		/** @brief A billboard's rotation turned to a camera, as AE 71061 does it. */
		RE::NiMatrix3 TurnedRotation(const RE::NiMatrix3& a_base, const RE::NiPoint3& a_pivot, std::uint32_t a_mode, const Viewer& a_camera);

		/**
		 * @brief What a geometry under n billboards is turned from, as rows of four floats without padding, so it hashes by its bytes:
		 * - n + 1 matrices of three rows: the outermost billboard's world before its turn, each billboard to the next, the last to the geometry.
		 * - For a skin whose bones hang under the last billboard, two matrices a bone: that billboard to the skin's space with every lag at rest,
		 *   and the lag as a translation in the world.
		 * - The model bound, then a row per billboard: x its face mode, y n.
		 */
		using TurnRows = std::vector<std::array<float, 4>>;
		using Turn = std::shared_ptr<const TurnRows>;
		inline std::uint32_t TurnBillboards(const TurnRows& a_turn) { return static_cast<std::uint32_t>(a_turn.back()[1]); }
		/** @brief The matrices' rows, which blend. */
		inline std::uint32_t TurnBlendedRows(const TurnRows& a_turn) { return static_cast<std::uint32_t>(a_turn.size()) - 1 - TurnBillboards(a_turn); }
		inline std::uint32_t TurnBones(const TurnRows& a_turn) { return (TurnBlendedRows(a_turn) - 3 * (TurnBillboards(a_turn) + 1)) / 6; }
		/** @brief Three a bone. 0 without a skin whose bones all hang under the last billboard. */
		inline std::uint32_t TurnPaletteRows(const TurnRows& a_turn) { return 3 * TurnBones(a_turn); }
		inline bool SameTurn(const Turn& a_a, const Turn& a_b) { return a_a == a_b || (a_a && a_b && *a_a == *a_b); }

		/**
		 * @brief Reads the engine. Null when no billboard is above the geometry or it is a particle system, which isn't placed by its own world.
		 * With a turn, a_out's world and bound are the unturned ones.
		 */
		Turn SampleTurn(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out);

		/** @brief The world, bound and TurnPaletteRows rows seen from a_camera. a_rows: a_turn's TurnBlendedRows rows, or blended ones. */
		void TurnTo(const TurnRows& a_turn, const float* a_rows, const Viewer& a_camera, float (&a_world)[12], float (&a_bound)[4], float* a_palette);
	}
}
