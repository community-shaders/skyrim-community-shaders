#include "FeatureBuffer.h"

#include <array>
#include <optional>
#include <tuple>
#include <type_traits>

#include "Features/AtmosphericOptics.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExponentialHeightFog/ExponentialHeightFogPasses.h"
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

namespace
{
	// The render graph's fog volumes take a new slice count at the next frame boundary, so the readers use the count they have.
	ViewAtmosphere::GpuSettings ViewAtmosphereBufferData()
	{
		auto data = globals::features::viewAtmosphere.GetCommonBufferData();
		if (const auto slices = ExponentialHeightFogPasses::Get().Slices()) {
			data.nearSlices = slices->first;
			data.middleSlices = slices->second;
		}
		return data;
	}

	/** @brief Every feature's block, in the order of FeatureData in SharedData.hlsli. */
	auto MakeBlocks(bool a_inWorld)
	{
		return std::tuple{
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
			globals::features::atmosphericOptics.GetCommonBufferData()
		};
	}

	using Blocks = decltype(MakeBlocks(false));

	/**
	 * @brief The blocks that change between a render's first shared constants and its last. Everything else is a function of the snapshot,
	 * the settings and the camera, which stand from the render's start. The height fog's volume switch and slice counts can also change,
	 * in the render that starts or stops the fog volume; the rest of that render keeps the first values.
	 */
	void UpdateLateBlocks(Blocks& a_blocks, bool a_inWorld)
	{
		// EarlyPrepass moves its light and can switch its map.
		std::get<TerrainShadows::PerFrame>(a_blocks) = globals::features::terrainShadows.GetCommonBufferData();
		// EarlyPrepass sizes the shadow cache, and the filter's radius is there only while the world is recorded.
		std::get<LightLimitFix::PerFrame>(a_blocks) = globals::features::lightLimitFix.GetCommonBufferData();
		// Only the world has a probe grid.
		std::get<Skylighting::SkylightingCB>(a_blocks) = globals::features::skylighting.GetCommonBufferData(a_inWorld);
		// The reflection faces capture the clouds, and their copy is queued after them.
		std::get<CloudShadows::GpuSettings>(a_blocks).occlusionCurrent = globals::features::cloudShadows.OcclusionCurrent() ? 1.0f : 0.0f;
	}

	constexpr std::size_t kPackedBytes = []<class... Ts>(std::type_identity<std::tuple<Ts...>>) {
		static_assert(((sizeof(Ts) % 16 == 0) && ...));
		return (... + sizeof(Ts));
	}(std::type_identity<Blocks>{});
}

std::span<const std::byte> GetFeatureBufferData(bool a_inWorld, bool a_newRender)
{
	static std::optional<Blocks> blocks;
	alignas(16) static std::array<std::byte, kPackedBytes> packed;
	if (a_newRender || !blocks)
		blocks.emplace(MakeBlocks(a_inWorld));
	else
		UpdateLateBlocks(*blocks, a_inWorld);
	std::apply([](const auto&... a_blocks) {
		std::size_t offset = 0;
		((std::memcpy(packed.data() + offset, &a_blocks, sizeof(a_blocks)), offset += sizeof(a_blocks)), ...);
	},
		*blocks);
	return packed;
}
