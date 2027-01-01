#pragma once

#include "Snapshot/FrameSnapshot.h"

#include "RE/N/NiFrustum.h"
#include "RE/N/NiPoint3.h"
#include "RE/N/NiTransform.h"

#include <array>

/**
 * @brief The precipitation occlusion maps' cameras and projections as values, so the render side reads no engine state. Ports of
 * Precipitation::ComputeProjection (SE 25643, AE 26185) and RenderMask (SE 25642, AE 26184). The capture runs them once per update. Skylighting computes
 * its sky map's camera on the render side, since its direction is a render frame's sample.
 */
namespace Snapshot::PrecipitationOcclusion
{
	/** @brief What ComputeProjection leaves on the precipitation's NiCamera. */
	struct MapCamera
	{
		bool valid = false;
		RE::NiTransform world{};
		RE::NiFrustum frustum{};
		std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom
		bool operator==(const MapCamera& a_other) const;
	};

	struct MapCameraFixed
	{
		std::array<float, 4> port{};
		float scale = 1.0f;
		float minNear = 0.0f;
		float maxFarNearRatio = 1.0f;
		bool operator==(const MapCameraFixed&) const = default;
	};

	struct WorldEye
	{
		RE::NiPoint3 position{};
		RE::NiPoint3 forward{};  // the world rotation's first column; zero centres the box on the eye
	};

	/** @brief Precipitation::ComputeProjection's inputs. */
	struct ProjectionInputs
	{
		RE::NiPoint3 direction{};        // the precipitation shader's
		float cubeSize = 0.0f;           // the same
		RE::NiPoint3 previousForward{};  // the occlusion camera's world forward before the call
		WorldEye eye{};
		MapCameraFixed fixed{};
	};

	struct Block
	{
		static constexpr BlockId kId = BlockId::PrecipitationOcclusion;

		bool precipitation = false;  // the sky has a Precipitation
		bool object = false;         // its current or last precipitation geometry exists
		bool engineMask = false;     // Main::Precipitation::RenderOcclusion's test
		MapCameraFixed fixed{};
		RE::NiPoint3 direction{};  // ComputeProjection's inputs, for DrawnMask
		float cubeSize = 0.0f;
		RE::NiPoint3 previousForward{};
		MapCamera mask{};  // the precipitation mask's camera on the game side
		bool operator==(const Block&) const = default;
	};

	/**
	 * @brief The same camera as Precipitation::ComputeProjection to the bit. a_adjust changes the frustum before its near plane is clamped (Skylighting's
	 * quarter hook).
	 */
	MapCamera Compute(const ProjectionInputs& a_inputs, void (*a_adjust)(RE::NiFrustum&) = nullptr);

	/** @brief The occlusion projection Precipitation::RenderMask sets, in the engine's layout (transposed). */
	std::array<float, 16> Projection(const MapCamera& a_camera, const RE::NiPoint3& a_eye);

	WorldEye EyeOf(const CameraView& a_view);

	/** @brief The mask's camera for the drawn camera, half a cube ahead of it as the drawn rain and snow are. Render owner. */
	MapCamera DrawnMask(const Block& a_block);

	/** @brief DrawnMask's projection, from the drawn eye. Render owner. */
	std::array<float, 16> DrawnProjection(const Block& a_block);

	/** @brief The rain or snow that is fading out, or null. An interior has none: what falls outside does not come in with the player. */
	RE::BSGeometry* FadingFall(const RE::Precipitation& a_precipitation);

	void Capture(Builder& a_builder);

	const Block* Current();
}
