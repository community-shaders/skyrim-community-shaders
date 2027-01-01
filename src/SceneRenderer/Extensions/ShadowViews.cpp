#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Render/Internal.h"

namespace SceneRenderer::Extensions
{
	static_assert(kShadowEngineModes == Draws::kShadowModeCount && kOcclusionMaps == kOcclusionViews);
	static_assert(static_cast<std::size_t>(Api::OcclusionMap::Sky) == kOcclusionSky &&
				  static_cast<std::size_t>(Api::OcclusionMap::Precipitation) == kOcclusionPrecipitation);

	namespace
	{
		void FillRegistered(OcclusionMapEntry& a_entry, const Api::OcclusionMapContribution& a_map)
		{
			a_entry.registered = true;
			a_entry.technique = a_map.technique;
			a_entry.minRadius = a_map.minRadius;
			a_entry.floorHeight = a_map.floorHeight;
			a_entry.name = a_map.name;
			a_entry.importTarget = a_map.importTarget;
			a_entry.camera = a_map.camera;
		}

		void DeriveShadowOrders(ShadowViewSet& a_set)
		{
			for (std::uint32_t m = 0; m < Draws::kFirstOcclusionMode; ++m)
				a_set.phaseOfMode[m] = SetPhaseOfMode(m);
			a_set.readinessOrder[a_set.readinessCount++] = kSetCaster;
			a_set.readinessOrder[a_set.readinessCount++] = kSetCasterPoint;
			for (std::uint32_t v = 0; v < kOcclusionMaps; ++v) {
				const auto& map = a_set.maps[v];
				a_set.phaseOfMode[Draws::OcclusionModeOf(v)] = map.phase;
				if (!map.registered)
					continue;
				a_set.readinessOrder[a_set.readinessCount++] = map.phase;
			}
			a_set.importOrder = { Api::OcclusionMap::Precipitation, Api::OcclusionMap::Sky };
		}
	}

	void ResolveShadowViews(std::span<const Api::OcclusionMapContribution, kOcclusionMaps> a_maps)
	{
		ShadowViewSet set;
		static_assert(kOcclusionSky == 0 && kOcclusionPrecipitation == 1);
		for (std::size_t v = 0; v < a_maps.size(); ++v) {
			set.maps[v].phase = static_cast<std::uint8_t>(kSetOccluderSky << v);
			set.maps[v].viewBit = Draws::kViewSkyOccluder << v;
			if (a_maps[v].map < Api::OcclusionMap::Count)
				FillRegistered(set.maps[v], a_maps[v]);
		}
		DeriveShadowOrders(set);
		Detail::resolvedShadowViews = std::move(set);
	}
}
