#pragma once

#include "SceneRenderer/Api/ShadowViews.h"
#include "SceneRenderer/Settings/Toggles.h"

#include "RE/N/NiFrustum.h"
#include "RE/N/NiTransform.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

struct ID3D11Texture2D;
struct ID3D11DepthStencilView;

namespace org
{
	class Resource;
}

namespace RE
{
	class NiAVObject;
}

namespace SceneRenderer::Api
{
	// The answer of a map's importTarget. A graph-owned target also gives its graph resource, which the shadow epoch declares instead of
	// importing again.
	class OcclusionTargetImport
	{
	public:
		bool supplied = false;
		ID3D11Texture2D* texture = nullptr;
		ID3D11DepthStencilView* view = nullptr;
		std::shared_ptr<org::Resource> graph;
	};

	// What a map's technique reads of the walked object. The nearest fade node's BSX flags are only walked when asked for.
	class OccluderLeaf
	{
	public:
		std::uint64_t flags = 0;    // BSShaderProperty::flags
		bool alphaTesting = false;  // NiAlphaProperty::GetAlphaTesting
		bool referenced = false;    // its node has a reference
									// Of the nearest fade node above the object, or -1.
		std::int32_t NearestFadeNodeBsx() const { return nearestFadeBsx(*this); }

		// What NearestFadeNodeBsx walks.
		const void* scene = nullptr;
		const void* records = nullptr;
		std::int32_t (*nearestFadeBsx)(const OccluderLeaf& a_leaf) = nullptr;
	};

	// Leave it invalid when the view is not set up.
	class OcclusionCamera
	{
	public:
		bool valid = false;
		RE::NiTransform world{};
		RE::NiFrustum frustum{};
		std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom
	};

	// Target i is marked with stencil i + 1.
	class ShadowFocusTargets
	{
	public:
		static constexpr std::uint32_t kMax = 4;  // the shadow mask's FocusShadowMapProj slots
		std::uint32_t count = 0;
		std::array<const RE::NiAVObject*, kMax> targets{};
	};
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kOcclusionMaps = static_cast<std::size_t>(Api::OcclusionMap::Count);
	// Plain, clamped and paraboloid, then one per map. Both counts are checked where they are defined.
	inline constexpr std::size_t kShadowEngineModes = 3 + kOcclusionMaps;

	struct OcclusionMapEntry
	{
		bool registered = false;
		std::uint8_t phase = 0;                                          // set for every map
		std::uint32_t viewBit = 0;                                       // as phase
		std::uint32_t (*technique)(const Api::OccluderLeaf&) = nullptr;  // per walked entry
		bool minRadius = false;                                          // kCullMinRadius
		float (*floorHeight)() = nullptr;                                // null means no floor
		std::string name;
		void (*importTarget)(Api::OcclusionTargetImport&) = nullptr;  // null: the engine's mask
		void (*camera)(Api::OcclusionCamera&) = nullptr;
	};
	struct ShadowViewSet
	{
		std::array<OcclusionMapEntry, kOcclusionMaps> maps;
		// Each mode's set phase.
		std::array<std::uint8_t, kShadowEngineModes> phaseOfMode{};
		// The phases the set decision tests readiness for, in order: casters first, then the registered maps in slot order.
		std::array<std::uint8_t, 2 + kOcclusionMaps> readinessOrder{};
		std::uint32_t readinessCount = 0;
		std::array<Api::OcclusionMap, kOcclusionMaps> importOrder{};  // of the map targets
	};

	namespace Detail
	{
		inline ShadowViewSet resolvedShadowViews;
	}

	inline const ShadowViewSet& ShadowViewsSet() { return Detail::resolvedShadowViews; }
	inline const OcclusionMapEntry& OcclusionMapOf(std::uint32_t a_map) { return ShadowViewsSet().maps[a_map]; }
	// Whether DCLF draws occlusion map a_map.
	inline bool OcclusionOn(std::uint32_t a_map) { return a_map < kOcclusionMaps && OcclusionMapOf(a_map).registered; }
	void ResolveShadowViews(std::span<const Api::OcclusionMapContribution, kOcclusionMaps> a_maps);
}
