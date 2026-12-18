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
	 * @brief Placement rows for geometry under NiBillboardNodes, which DCLF turns to the camera each render draws with.
	 *
	 * The engine turns a billboard during culling (NiBillboardNode::OnVisible, 0x140d3f720), so the worlds below one are those of
	 * whichever camera culled it last. DCLF reads none of them. A sample holds what the turn starts from, and the frame values' upload
	 * turns it, after the presentation blend and with the render's drawn camera, so every pass reads one finished row.
	 *
	 * Only a camera's cull turns a billboard in the engine, never a light's, so shadows use the main camera's turn there too.
	 */
	namespace PlacementRows
	{
		/**
		 * @brief An NiBillboardNode's face mode, userFlags (+0x128) & 7. Read at the offset because CommonLib's member is at the wrong
		 * offset in this build and reads 0 for ROTATE_ABOUT_UP nodes.
		 */
		std::uint32_t BillboardFaceMode(const void* a_node);

		/** @brief A camera's world axes and position, as 0x140d3e650 reads them: its rotation's columns are forward, up and right. */
		struct Viewer
		{
			RE::NiPoint3 forward, up, right, eye;

			static Viewer Of(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
			{
				const auto& r = a_rotation.entry;
				return { { r[0][0], r[1][0], r[2][0] }, { r[0][1], r[1][1], r[2][1] }, { r[0][2], r[1][2], r[2][2] }, a_eye };
			}
		};

		/** @brief A billboard node's rotation as 0x140d3e650 turns it to a camera, from its rotation and place before the turn. */
		RE::NiMatrix3 TurnedRotation(const RE::NiMatrix3& a_base, const RE::NiPoint3& a_pivot, std::uint32_t a_mode, const Viewer& a_camera);

		/**
		 * @brief What a geometry under n billboards is turned from, as rows of four floats with no padding, so it compares and hashes by
		 * its bytes: n + 1 matrices of three rows (the outermost billboard's world before its turn, then from each billboard to the next
		 * one below it, and from the last to the geometry), for a skin whose bones hang under the last billboard two matrices a bone
		 * (from that billboard to the skin's space with every lag at rest, then the lag as a translation in the world), the model bound, and
		 * a row for each billboard whose x is its face mode and whose y is n.
		 */
		using TurnRows = std::vector<std::array<float, 4>>;
		using Turn = std::shared_ptr<const TurnRows>;
		inline std::uint32_t TurnBillboards(const TurnRows& a_turn) { return static_cast<std::uint32_t>(a_turn.back()[1]); }
		/** @brief The rows that blend, all of them matrices. */
		inline std::uint32_t TurnBlendedRows(const TurnRows& a_turn) { return static_cast<std::uint32_t>(a_turn.size()) - 1 - TurnBillboards(a_turn); }
		inline std::uint32_t TurnBones(const TurnRows& a_turn) { return (TurnBlendedRows(a_turn) - 3 * (TurnBillboards(a_turn) + 1)) / 6; }
		/** @brief The palette rows a_turn gives, three a bone. 0 when the geometry has no skin or its bones don't all hang under its last billboard. */
		inline std::uint32_t TurnPaletteRows(const TurnRows& a_turn) { return 3 * TurnBones(a_turn); }
		inline bool SameTurn(const Turn& a_a, const Turn& a_b) { return a_a == a_b || (a_a && a_b && *a_a == *a_b); }

		/**
		 * @brief A geometry's turn, or null when no billboard is above it or it is a particle system, which is not placed by its own world.
		 * With one, a_out's world and bound are the unturned ones, which no cull changes. Reads the engine.
		 */
		Turn SampleTurn(const RE::BSGeometry& a_geometry, BindlessPlacement& a_out);

		/**
		 * @brief The world and bound of a_turn's geometry seen from a_camera, and its TurnPaletteRows rows in a_palette (four floats each).
		 * a_rows: its TurnBlendedRows rows, or blended ones in their place.
		 */
		void TurnTo(const TurnRows& a_turn, const float* a_rows, const Viewer& a_camera, float (&a_world)[12], float (&a_bound)[4], float* a_palette);
	}
}
