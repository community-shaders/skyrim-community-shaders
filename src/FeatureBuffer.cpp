#include "FeatureBuffer.h"

#include <array>

#include "Features/AtmosphericOptics.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExponentialHeightFog/ORGExponentialHeightFog.h"
#include "Features/ExtendedHorizon.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/GrassLighting.h"
#include "Features/HairSpecular.h"
#include "Features/IBL.h"
#include "Features/LODBlending.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RealRain.h"
#include "Features/Skin.h"
#include "Features/Skylighting.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/ViewAtmosphere.h"
#include "Features/WetnessEffects.h"
#include "TruePBR.h"

template <class... Ts>
std::pair<unsigned char*, size_t> _GetFeatureBufferData(const Ts&... feat_datas)
{
	// The packed size is a compile-time constant, so reuse one aligned, thread-local buffer
	// instead of allocating/freeing every UpdateSharedData call. The returned pointer is
	// non-owning and must NOT be deleted by the caller.
	static_assert(((sizeof(Ts) % 16 == 0) && ...));
	constexpr size_t totalSize = (... + sizeof(Ts));
	alignas(16) static thread_local std::array<unsigned char, totalSize> storage;
	size_t offset = 0;

	([&] {
		std::memcpy(storage.data() + offset, &feat_datas, sizeof(feat_datas));
		offset += sizeof(feat_datas);
	}(),
		...);

	return std::make_pair(storage.data(), storage.size());
}

namespace
{
	// The render graph's fog volumes take a new slice count at the next frame boundary, so the readers use the count they have.
	ViewAtmosphere::GpuSettings ViewAtmosphereBufferData()
	{
		auto data = globals::features::viewAtmosphere.GetCommonBufferData();
		if (const auto slices = ORGExponentialHeightFog::Get().Slices()) {
			data.nearSlices = slices->first;
			data.middleSlices = slices->second;
		}
		return data;
	}
}

std::pair<unsigned char*, size_t> GetFeatureBufferData(bool a_inWorld)
{
	return _GetFeatureBufferData(
		globals::features::grassLighting.settings,
		globals::features::extendedMaterials.settings,
		globals::features::dynamicCubemaps.GetCommonBufferData(),
		globals::features::terrainShadows.GetCommonBufferData(),
		globals::features::lightLimitFix.GetCommonBufferData(),
		globals::features::wetnessEffects.GetCommonBufferData(),
		globals::features::skylighting.GetCommonBufferData(a_inWorld),
		globals::features::cloudShadows.GetCommonBufferData(),
		globals::features::lodBlending.settings,
		globals::features::hairSpecular.settings,
		globals::features::terrainVariation.settings,
		globals::features::ibl.GetCommonBufferData(),
		globals::features::extendedTranslucency.GetCommonBufferData(),
		globals::features::linearLighting.GetCommonBufferData(),
		globals::features::effects11.GetCommonBufferData(),
		globals::features::terrainBlending.GetCommonBufferData(),
		globals::features::exponentialHeightFog.GetCommonBufferData(),
		globals::features::truePBR.settings,
		globals::features::skin.GetCommonBufferData(),
		globals::features::extendedHorizon.GetCommonBufferData(),
		globals::features::physicalSky.cbData,
		globals::features::realRain.GetCommonBufferData(),
		ViewAtmosphereBufferData(),
		globals::features::proceduralSun.GetCommonBufferData(),
		globals::features::proceduralAurora.GetCommonBufferData(),
		globals::features::atmosphericOptics.GetCommonBufferData());
}
