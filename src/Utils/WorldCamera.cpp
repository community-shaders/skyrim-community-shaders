#include "WorldCamera.h"

#include "Globals.h"
#include "Snapshot/EngineReads.h"

namespace
{
	// Mirrors RE::BSGraphics::CameraStateData and its GetViewData/GetPosAdjust accessors, which the
	// multi-runtime build of CS's CommonLib leaves out.
	struct CameraStateData
	{
		RE::BSGraphics::ViewData* GetViewData() noexcept { return &camViewData; }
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
	static_assert(offsetof(CameraStateData, camViewData) == 0x10);
	static_assert(offsetof(CameraStateData, posAdjust) == 0x260);
	static_assert(offsetof(CameraStateData, useJitter) == 0x284);
	static_assert(sizeof(CameraStateData) == 0x290);

	// Mirrors RE::BSGraphics::State::FindCameraDataCache, stepping by the full entry size.
	CameraStateData* FindCameraDataCache(const RE::NiCamera* a_camera, bool a_useJitter)
	{
		auto& table = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData().cameraDataCacheA;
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
	bool GetWorldCameraData(WorldCameraData& a_out)
	{
		const auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
		if (!camera || !globals::game::graphicsState)
			return false;

		auto* entry = FindCameraDataCache(camera, true);
		if (!entry)
			entry = FindCameraDataCache(camera, false);
		if (!entry)
			return false;

		// ViewData holds row-vector matrices; PerFrame stores them transposed.
		const DirectX::SimpleMath::Matrix viewProj = entry->GetViewData()->viewProjMat;
		a_out.posAdjust = *entry->GetPosAdjust();
		a_out.viewProj = viewProj.Transpose();

		return true;
	}
}
