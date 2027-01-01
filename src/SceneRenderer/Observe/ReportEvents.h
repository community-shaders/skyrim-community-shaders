#pragma once

// The points where Core hands work to the diagnostics' reports and captures. Diagnostics subscribes to them at Install (Hooks.h),
// so Core names no diagnostics code: with nothing subscribed each point costs one flag test.

#include <array>
#include <cstdint>
#include <span>

namespace SceneRenderer
{
	namespace Api
	{
		class PassContext;
		class PassOut;
	}
	namespace Scene
	{
		class Coordinator;
	}
}

namespace DCLF::Diagnostics
{
	/** @brief The frame's report lines are due. Render thread, Present, while DCLF runs. */
	struct RenderThreadReport
	{
		std::uint32_t frame;
	};

	/** @brief A coordinator pass ended at sceneFrame. Coordinator. */
	struct ScenePassReport
	{
		SceneRenderer::Scene::Coordinator& store;
		std::uint32_t sceneFrame;
	};

	/**
	 * @brief The object picture's pass (diag.object-picture). Diagnostics sets both at Install; while they are null the depth epoch
	 * never asks for the picture.
	 */
	struct ObjectPictureHooks
	{
		bool (*wanted)() = nullptr;
		void (*emit)(const SceneRenderer::Api::PassContext& a_context, SceneRenderer::Api::PassOut& a_out) = nullptr;
	};
	inline ObjectPictureHooks objectPicture;
}
