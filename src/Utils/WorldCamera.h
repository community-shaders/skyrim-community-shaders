#pragma once

namespace Util
{
	/** @brief The world camera's camera-table entry in the form State::SetCameraData uploads to PerFrame. */
	struct WorldCameraData
	{
		RE::NiPoint3 posAdjust;
		DirectX::SimpleMath::Matrix viewProj;  // Transposed like PerFrame's CameraViewProj
	};

	/**
	 * @brief Reads the world camera's entry from BSGraphics::State::cameraDataCacheA.
	 *
	 * Prefers the jittered entry the scene uses, else the unjittered one.
	 * @return False when there is no world camera or the table has no entry for it.
	 */
	bool GetWorldCameraData(WorldCameraData& a_out);
}
