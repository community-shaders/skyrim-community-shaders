#pragma once

// Rules for the parts of a material record that are the frame's. Pure functions.

#include <array>
#include <cstdint>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "SceneRenderer/Shading/MaterialWrites.h"

struct ID3D11ShaderResourceView;

namespace SceneRenderer
{
	struct MaterialRecord;
	namespace MaterialPort
	{
		struct MaterialFrame;
	}

	/**
	 * @brief Where a material record's values come from. The material's own fields only change with a write, which captures it again.
	 * TexcoordOffset reads the buffer the engine flips every frame. A change of a shader-object or global value evaluates every record again.
	 * The character light's t11 view is the frame's, so records keep only its modes.
	 */
	namespace MaterialSources
	{
		/** @brief Drops the view, not the modes, at a character-light pass's t11. */
		void StripFrameViews(MaterialRecord& a_record, std::uint32_t a_passDescriptor);
		bool FrameCharacterLight(std::uint32_t a_passDescriptor);
		/** @brief A bit per texture slot declared as a cube. */
		std::uint32_t CubeSlots(std::uint8_t a_kind, std::uint32_t a_passDescriptor);

		/** @brief Keeps the values the frame's rows hold, so they never make a record differ: the texture transform and a port's declared frame variables. */
		void KeepFrameVariables(const MaterialRecord& a_from, MaterialRecord& a_to);
	}
}
