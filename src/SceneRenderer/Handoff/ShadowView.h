#pragma once

#include "Snapshot/ShadowCameras.h"

#include <array>
#include <cstdint>

namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer
{
	/**
	 * @brief One shadow map draw of a light: a sun cascade, a spot light's frustum, a point light's hemisphere or a focus shadow. The light
	 * set makes it, and the shadow epoch draws it (IndirectDraws::CaptureShadowView).
	 */
	struct ShadowView
	{
		/** @brief The light's kind. */
		enum class Kind : std::uint8_t
		{
			Directional,
			Frustum,
			Parabolic,  // point lights, two hemispheres in one slice
		};
		static const char* KindName(Kind a_kind)
		{
			constexpr std::array<const char*, 3> kNames{ "directional", "frustum", "parabolic" };
			return kNames[static_cast<std::size_t>(a_kind)];
		}

		Kind kind = Kind::Frustum;
		std::uint32_t descriptor = 0;  // index in the light's descriptor array, or in its focus descriptors
		bool focus = false;
		std::uint32_t mode = 0;           // the accumulator's render mode: 0xD plain, 0xE clamped, 0xF paraboloid
		std::array<float, 2> parabola{};  // a paraboloid's radius and side
		std::int32_t target = -1;         // the depth target and slice it draws into
		std::uint32_t slice = 0;
		bool clear = false;                           // the slice is cleared before the draw
		const RE::NiAVObject* focusTarget = nullptr;  // a key: a focus view draws only this object's members
		DCLF::ShadowCameras::Camera camera;
	};
}
