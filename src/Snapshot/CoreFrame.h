#pragma once

#include "Snapshot/FrameSnapshot.h"
#include "Utils/ColorSpace.h"

#include <array>
#include <cstdint>
#include <source_location>

namespace Snapshot
{
	/** @brief One cell wider than the shaders' 5x5. */
	inline constexpr int kWaterCells = 7;

	/**
	 * @brief The game data the shared frame state reads (State::UpdateSharedData and the Util helpers). Captured before the features, which can read it
	 * through Builder::Built().
	 */
	struct CoreFrame
	{
		static constexpr BlockId kId = BlockId::CoreFrame;

		/** @brief The world camera's frustum, or the engine's own copy while there is none. */
		float cameraNear = 0.0f;
		float cameraFar = 0.0f;
		float drClampOffset = 0.0f;
		float inverseGamma = 1.0f;
		/** @brief Horizontal, as drawn: PlayerCamera::worldFOV plus fovOffset. */
		float fovDegrees = 0.0f;
		/** @brief Util::IsInterior: an interior cell, or a worldspace without sky or with fixed dimensions. */
		bool noSky = true;
		/** @brief The player's worldspace, null in an interior. A loading screen's menu needs a Util::FormReload::Reading to read it. */
		const RE::TESWorldSpace* worldspace = nullptr;

		RE::NiColor dirLightColor{};
		float dirLightFade = 0.0f;
		RE::NiPoint3 dirLightDirection{};
		/** @brief The colour is Sky Sync's working-space override (Linear Lighting does not convert it). */
		bool dirLightOverridden = false;
		/** @brief Linear Lighting's scale for the light (1 when overridden). */
		float sunlightScale = 1.0f;
		/** @brief The directional ambient (DALC): rotate rows, then translate. */
		std::array<float, 12> dalc{};

		/** @brief Directions are zero for a body the sky does not have. */
		bool hideSky = false;
		bool fullSky = false;  // Sky::mode is kFull: an exterior sky
		float4 sunDirection{};
		float4 masserDirection{};
		float4 secundaDirection{};
		Util::ColorSpace::LightColor sun{};  // the disc's blend colour, or the default
		Util::ColorSpace::LightColor masser{};
		Util::ColorSpace::LightColor secunda{};

		/** @brief Geometry the sky permutation compares draws with: cloud layer 28, Secunda's meshes. Never dereferenced on the render side. */
		EngineRef noScatteringCloud;
		EngineRef secundaMoonMesh;
		EngineRef secundaShadowMesh;

		/**
		 * @brief Water colour and absolute height (w) around waterCell, x fastest; -FLT_MAX where there is no cell. State::UpdateSharedData takes the 5x5
		 * around the drawn eye's cell, which can be a cell away from the snapshot's.
		 */
		std::array<float4, kWaterCells * kWaterCells> water{};
		/** @brief The main camera's cell: its eye over 4096, floored, as SharedData::GetWaterData counts cells. */
		std::array<std::int32_t, 2> waterCell{};

		bool operator==(const CoreFrame&) const = default;
	};

	/** @brief Before the feature captures. Game thread. */
	void CaptureCore(Builder& a_builder);

	/** @brief The adopted snapshot's, or a default block before the first one. Render owner. */
	const CoreFrame& Core(std::source_location a_where = std::source_location::current());
}
