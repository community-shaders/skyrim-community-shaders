#pragma once

namespace Util
{
	/**
	 * @brief Reads the world camera's posAdjust from BSGraphics::State::cameraDataCacheA.
	 *
	 * State::SetCameraData uploads this value to PerFrame, so it matches what the world camera draws with.
	 * Prefers the jittered entry the scene uses, else the unjittered one.
	 * @return False when there is no world camera or the table has no entry for it.
	 */
	bool GetWorldCameraPosAdjust(RE::NiPoint3& a_out);
}
