#pragma once

// What the main camera's cull reads besides the frustum, from a walk a feature (Features/Portals) makes after Main::Update's own.
// Each fade root gets an index into the feature's programs, which only the GPU cull shaders decode.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace SceneRenderer::Api
{
	class CullBindingSelect;

	/**
	 * @brief The buffers Core's cull reads at fixed descriptor words.
	 *
	 * - RootStates: the published states a frame's cull reads. May alternate by frame.
	 * - RootStepStates: the root state step's own rows for this frame, read by the visibility events.
	 * - StrictGates: each gate's verdict per portal-strict light, and the lights' portal programs. ObjectGates has each object's gate.
	 */
	enum class CullBindingSlot : std::uint8_t
	{
		Programs,
		RootPrograms,
		RootRows,
		RootStates,
		RootStepStates,
		RootSeeds,
		RootBounds,
		RootFrame,
		MemberQueries,
		MemberResults,
		StrictGates,
		ObjectGates,
		Count
	};

	/** @brief select runs on the render thread per pass or commit, and reads only handles made at scene setup, its pool and the frame. */
	struct CullBinding
	{
		CullBindingSlot slot = CullBindingSlot::Count;
		std::string_view name;
		void (*select)(CullBindingSelect& a_select) = nullptr;
	};
}
