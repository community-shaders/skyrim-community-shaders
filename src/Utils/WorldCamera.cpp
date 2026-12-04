#include "WorldCamera.h"

#include "Globals.h"

namespace
{
	// Mirrors RE::BSGraphics::CameraStateData and its GetPosAdjust accessor, which the
	// multi-runtime build of CS's CommonLib leaves out.
	struct CameraStateData
	{
		RE::NiPoint3* GetPosAdjust() noexcept { return &posAdjust; }

		RE::NiCamera* referenceCamera;         // 000
		std::uint64_t pad008;                  // 008
		RE::BSGraphics::ViewData camViewData;  // 010
		RE::NiPoint3 posAdjust;                // 260
		RE::NiPoint3 currentPosAdjust;         // 26C
		RE::NiPoint3 previousPosAdjust;        // 278
		bool useJitter;                        // 284
		std::uint32_t numData;                 // 288
		std::uint32_t pad28C;                  // 28C
	};
	static_assert(offsetof(CameraStateData, posAdjust) == 0x260);
	static_assert(offsetof(CameraStateData, useJitter) == 0x284);
	static_assert(sizeof(CameraStateData) == 0x290);

	// Mirrors RE::BSGraphics::State::FindCameraDataCache, stepping by the full entry size.
	CameraStateData* FindCameraDataCache(const RE::NiCamera* a_camera, bool a_useJitter)
	{
		auto& table = globals::game::graphicsState->GetRuntimeData().cameraDataCacheA;
		auto* entries = reinterpret_cast<CameraStateData*>(table.data());

		for (std::uint32_t i = 0; i < table.size(); ++i) {
			if (entries[i].referenceCamera == a_camera && entries[i].useJitter == a_useJitter)
				return &entries[i];
		}

		return nullptr;
	}
}

namespace Util
{
	bool GetWorldCameraPosAdjust(RE::NiPoint3& a_out)
	{
		const auto* camera = RE::Main::WorldRootCamera();
		if (!camera || !globals::game::graphicsState)
			return false;

		auto* entry = FindCameraDataCache(camera, true);
		if (!entry)
			entry = FindCameraDataCache(camera, false);
		if (!entry)
			return false;

		a_out = *entry->GetPosAdjust();

		return true;
	}
}
