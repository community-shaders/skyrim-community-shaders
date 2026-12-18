#pragma once

#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <vector>

namespace SceneRenderer::Api
{
	class ShadowSourceCamera;
	class SunCascadeSink;
	class SunEntryPlanesSink;
}

namespace DCLF::Features::Shadows::Sun
{
	/**
	 * @brief The sun's views from the cameras Native::UpdateSunCamera just set up: each cascade's camera and the planes of each
	 * full-frustum process. Written in the game half.
	 */
	struct SunFrame
	{
		static constexpr std::uint32_t kMaxCascades = 4;

		/**
		 * @brief The view camera the cascades were fitted to, and the fit's own values. Native's render side reads them to fit the
		 * cascades again to the camera it draws with (Native::RefitSun).
		 */
		struct Fit
		{
			struct Cascade
			{
				RE::NiTransform world;               // the cascade camera's
				RE::NiFrustum frustum{};             // its final frustum, after SetViewFrustum's clamps
				float minNear = 0.0f;                // NiCamera::minNearPlaneDist
				float maxFarNearRatio = 0.0f;        // NiCamera::maxFarNearRatio
				std::array<std::int32_t, 4> port{};  // the descriptor's: left, right, top, bottom
				float unitsPerTexel = 0.0f;          // the descriptor's (+0xCC)
			};

			bool valid = false;
			RE::NiPoint3 eye{};               // the view camera's world position
			RE::NiMatrix3 rotation{};         // its world rotation: columns forward, up, right
			RE::NiFrustum frustum{};          // its view frustum
			float viewShadowDistance = 0.0f;  // the clamp of the view's far distance UpdateCamera read
			float fullWorldToCam[4][4]{};     // the full-frustum camera's, placed at fullEye
			RE::NiPoint3 fullEye{};
			std::array<float, 3> start{}, end{};  // the split distances
			std::uint32_t resolution = 0;         // the cascades' shadow map size
			std::array<Cascade, kMaxCascades> cascades{};
		};

		std::uint32_t sceneFrame = ~0u;
		std::uint32_t count = 0;
		std::array<ShadowCameras::Camera, kMaxCascades> cascades{};
		std::vector<ShadowCameras::Planes> fullFrusta;  // what each process of the full-frustum cull tests (Process2), by process
		Fit fit;
		bool valid = false;

		/** @brief Cascade a_descriptor of this frame's views, or null. */
		const ShadowCameras::Camera* CascadeOf(std::uint32_t a_descriptor, std::uint32_t a_sceneFrame) const
		{
			if (!valid || sceneFrame != a_sceneFrame || a_descriptor >= count || !cascades[a_descriptor].valid)
				return nullptr;
			return &cascades[a_descriptor];
		}
	};

	/** @brief The board. Game half. Its storage is reused in place. */
	SunFrame& SunBoard();

	/**
	 * @brief Records the sun's views. Everything derived uses the engine's own arithmetic (ShadowCameras). Game half.
	 */
	class SunViews
	{
	public:
		static SunViews& Get();
		/**
		 * @brief Records the sun's views from its cameras, after Native::UpdateSunCamera fitted them to a_view, and the fit's values
		 * (SunFrame::Fit).
		 */
		void Update(const void* a_light, const RE::NiCamera& a_view);

	private:
		SunViews() = default;
	};

	/** @brief The Sun source's camera, from the board. */
	void SunCamera(Api::ShadowSourceCamera& a_camera);
	/** @brief This frame's sun cascades, in descriptor order. */
	void SampleSunCascades(Api::SunCascadeSink& a_sink);
	/** @brief The full-frustum planes of a_frame or the one before. */
	bool SampleSunEntryPlanes(Api::SunEntryPlanesSink& a_sink, std::uint32_t a_frame);
}
