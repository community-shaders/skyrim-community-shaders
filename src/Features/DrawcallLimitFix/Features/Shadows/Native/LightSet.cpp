// The shadow light set's values and its hand-over from the game side to the render side (see LightSet.h). The capture itself is
// NativeCasters.cpp's, next to the selection.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Snapshot/FrameCamera.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "RenderGraph/FrameAnchors.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace DCLF::Features::Shadows::Native
{
	namespace
	{
		namespace Address
		{
			// The shadow settings the masks read (AE, SE).
			inline constexpr DCLF::Engine::Offset kSceneShadows{ { 390933 }, { 513204 } };     // bool: the scene's shadows are on
			inline constexpr DCLF::Engine::Offset kFilterMode{ { 390942 }, { 513194 } };       // std::uint32_t: the shadow filter; 2 and 3 (AE 1.7: 2-4) take the Poisson radius
			inline constexpr DCLF::Engine::Offset kFilterBits{ { 390941 }, { 513193 } };       // std::uint32_t: the filter's descriptor bits (AE 1.7: the filter's number, as kFilterMode); 0 samples t3
			inline constexpr DCLF::Engine::Offset kPoissonRadius{ { 391759 }, { 513773 } };    // float
			inline constexpr DCLF::Engine::Offset kMapResolution{ { 415268 }, { 528318 } };    // std::uint32_t
			inline constexpr DCLF::Engine::Offset kFarParam{ { 415264 }, { 528316 } };         // float: ShadowLightParam.z for a light with +0x63 set
			inline constexpr DCLF::Engine::Offset kSunBiasScale{ { 391869 }, { 513809 } };     // float: AlphaTestRef.y's factor for a cascaded light
			inline constexpr DCLF::Engine::Offset kSecondBiasScale{ { 391716 }, { 513749 } };  // float: AlphaTestRef.z's factor
			inline constexpr DCLF::Engine::Offset kBiasScale{ { 415265 }, { 528317 } };        // float: both biases' last factor
			inline constexpr DCLF::Engine::Offset kFocusFadeFar{ { 391768 }, { 513779 } };     // float: the focus shadows' fade end distance
			inline constexpr DCLF::Engine::Offset kFocusFadeStart{ { 391765 }, { 513777 } };   // float: where the fade starts, as a fraction of far^2
		}

		// BSShadowLight fields past CommonLib's.
		constexpr std::size_t kFarFlag = 0x63;         // bool
		constexpr std::size_t kSpotFalloff = 0x568;    // float: BSShadowFrustumLight's falloff
		constexpr std::size_t kSunSplitStart = 0x598;  // float[3]: BSShadowDirectionalLight's cascade starts
		constexpr std::size_t kSunSplitEnd = 0x5A4;    // float[3]: and ends

		template <class T>
		T Field(const void* a_object, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_object) + a_offset, sizeof(T));
			return value;
		}

		// Game side: the last set made. Render side: the set the render half adopted.
		std::shared_ptr<const LightSet> made;
		std::shared_ptr<const LightSet> adopted;
	}

	const ShadowLight* LightSet::Find(const RE::BSShadowLight* a_light) const
	{
		const auto found = std::ranges::find(lights, a_light, &ShadowLight::light);
		return found != lights.end() ? &*found : nullptr;
	}

	LightKind LightKindOf(const RE::BSShadowLight& a_light)
	{
		auto& light = const_cast<RE::BSShadowLight&>(a_light);
		return light.GetIsDirectionalLight() ? LightKind::Directional : light.GetIsParabolicLight() ? LightKind::Parabolic :
		                                                                                              LightKind::Frustum;
	}

	ShadowLight ReadLight(const RE::BSShadowLight& a_light)
	{
		auto& light = const_cast<RE::BSShadowLight&>(a_light);
		ShadowLight out;
		out.light = &a_light;
		out.kind = LightKindOf(a_light);
		out.omni = light.GetIsOmniLight();
		out.maps = light.shadowMapCount;
		const auto& data = light.GetRuntimeData();
		out.maskIndex = data.maskIndex;
		out.drawFocusShadows = data.drawFocusShadows;
		out.biasScale = data.shadowBiasScale;
		out.farFlag = Field<bool>(&a_light, kFarFlag);
		out.affectsLand = a_light.affectLand;
		out.lodDimmer = a_light.lodDimmer;
		if (out.kind == LightKind::Frustum && light.GetIsFrustumLight())
			out.spotFalloff = Field<float>(&a_light, kSpotFalloff);
		if (const auto* niLight = a_light.light.get()) {
			out.hasNiLight = true;
			out.hidden = niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden);
			const auto& lightData = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData();
			out.position = { niLight->world.translate.x, niLight->world.translate.y, niLight->world.translate.z };
			out.diffuse = { lightData.diffuse.red, lightData.diffuse.green, lightData.diffuse.blue };
			out.radius = lightData.radius.x;
			out.fade = lightData.fade;
		}
		out.descriptors = ReadDescriptors(a_light);
		if (out.drawFocusShadows) {
			// FUN_1414fbd30 projects one focus descriptor per focus target.
			const auto count = (std::min)(DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kFocusTargetCount), 4u);
			const auto& focus = data.focusShadowmapDescriptors;
			out.focus.resize(count);
			for (std::uint32_t i = 0; i < count; ++i) {
				auto& values = out.focus[i];
				values.target = static_cast<std::int32_t>(focus[i].renderTarget);
				values.slice = focus[i].shadowmapIndex;
				std::memcpy(values.lightTransform.data(), &focus[i].lightTransform, sizeof(values.lightTransform));
			}
		}
		return out;
	}

	std::vector<MapValues> ReadDescriptors(const RE::BSShadowLight& a_light)
	{
		const auto& descriptors = const_cast<RE::BSShadowLight&>(a_light).GetRuntimeData().shadowmapDescriptors;
		std::vector<MapValues> out;
		out.reserve(descriptors.size());
		for (const auto& descriptor : descriptors) {
			auto& values = out.emplace_back();
			values.target = static_cast<std::int32_t>(descriptor.renderTarget);
			values.slice = descriptor.shadowmapIndex;
			static_assert(sizeof(values.lightTransform) == sizeof(descriptor.lightTransform));
			std::memcpy(values.lightTransform.data(), &descriptor.lightTransform, sizeof(values.lightTransform));
			values.culls = descriptor.cullingProcess && descriptor.isEnabled;
		}
		return out;
	}

	std::vector<ShadowLight> ReadLights(const RE::ShadowSceneNode* a_node)
	{
		std::vector<ShadowLight> lights;
		if (!a_node)
			return lights;
		const auto& casters = const_cast<RE::ShadowSceneNode*>(a_node)->GetRuntimeData().shadowLightsAccum;
		// The masks' walk: each light takes as many slots as it has maps. A light with none ends it (the masks refuse it).
		for (std::uint32_t slot = 0; slot < casters.size();) {
			const auto* light = casters[slot];
			if (!light)
				break;
			lights.push_back(ReadLight(*light));
			if (!light->shadowMapCount)
				break;
			slot += light->shadowMapCount;
		}
		return lights;
	}

	MaskSettings ReadMaskSettings()
	{
		MaskSettings out;
		out.filterMode = DCLF::Engine::Global<std::uint32_t>(Address::kFilterMode);
		out.filterBits = DCLF::Engine::Global<std::uint32_t>(Address::kFilterBits);
		out.sceneShadows = DCLF::Engine::Global<bool>(Address::kSceneShadows);
		out.focusTargets = out.sceneShadows && DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kFocusTargetCount) != 0;
		out.poisson = DCLF::Engine::Global<float>(Address::kPoissonRadius);
		out.resolution = static_cast<float>(DCLF::Engine::Global<std::uint32_t>(Address::kMapResolution));
		out.farParam = DCLF::Engine::Global<float>(Address::kFarParam);
		out.biasScale = DCLF::Engine::Global<float>(Address::kBiasScale);
		out.sunBiasScale = DCLF::Engine::Global<float>(Address::kSunBiasScale);
		out.secondBiasScale = DCLF::Engine::Global<float>(Address::kSecondBiasScale);
		// SetupTechnique's FocusShadowFadeParam: each target's squared distance (the first float of its 16-byte entry) fades it out
		// between start * far^2 and far^2.
		out.focusCount = (std::min)(DCLF::Engine::Global<std::uint32_t>(DCLF::Engine::Address::kFocusTargetCount), 4u);
		if (out.focusCount) {
			const float fadeEnd = DCLF::Engine::Global<float>(Address::kFocusFadeFar);
			const float start = DCLF::Engine::Global<float>(Address::kFocusFadeStart);
			const float farSquared = fadeEnd * fadeEnd;
			const auto* targets = DCLF::Engine::Global<const std::byte*>(DCLF::Engine::Address::kFocusTargets);
			for (std::uint32_t i = 0; i < out.focusCount && targets; ++i) {
				const float distance = Field<float>(targets, std::size_t(i) * 16);
				out.focusFade[i] = start * farSquared <= distance ? (farSquared - distance) / (farSquared - start * farSquared) : 1.0f;
			}
		}
		return out;
	}

	SunSplits ReadSun(const RE::BSShadowLight* a_sun)
	{
		SunSplits out;
		if (!a_sun)
			return out;
		out.light = a_sun;
		out.maps = a_sun->shadowMapCount;
		for (std::uint32_t i = 0; i < (std::min)(out.maps, 3u); ++i) {
			out.start[i] = Field<float>(a_sun, kSunSplitStart + i * 4);
			out.end[i] = Field<float>(a_sun, kSunSplitEnd + i * 4);
		}
		return out;
	}

	void MadeSet(std::shared_ptr<const LightSet> a_set)
	{
		made = std::move(a_set);
	}

	std::shared_ptr<const LightSet> LastSet()
	{
		return made;
	}

	namespace
	{
		/**
		 * @brief a_set as this render frame draws it. Native's render side draws with its own camera (Snapshot::FrameCamera::View),
		 * which late look and the presentation blend move away from the camera the game half fitted the sun's cascades to. The copy
		 * carries the cascades refitted to the drawn camera (RefitSun): the board the maps, the caster culls and the colour pass read,
		 * and the light transforms the masks, Deferred and volumetric lighting read. Every reader of the frame reads the one copy.
		 * Guest and D3D11 have no boards and draw with the fitted camera: a_set as it is.
		 */
		std::shared_ptr<const LightSet> Drawn(std::shared_ptr<const LightSet> a_set)
		{
			if (!a_set || !a_set->boards.sun || !a_set->boards.sun->fit.valid || !a_set->sun.light || Scene::FrameView::InGameHalf() ||
				!Snapshot::FrameCamera::Owned() || !::FrameAnchors::IsRenderOwner())
				return a_set;
			const auto& drawn = Snapshot::FrameCamera::View();
			CascadeTransforms fitted{};
			const auto transforms = static_cast<std::uint32_t>((std::min)(a_set->sun.descriptors.size(), fitted.size()));
			for (std::uint32_t i = 0; i < transforms; ++i)
				fitted[i] = a_set->sun.descriptors[i].lightTransform;
			auto board = std::make_shared<Sun::SunFrame>();
			CascadeTransforms refitted{};
			std::array<bool, 3> moved{};
			if (!RefitSun(*a_set->boards.sun, drawn, fitted, transforms, *board, refitted, moved))
				return a_set;
			auto set = std::make_shared<LightSet>(*a_set);
			set->boards.sun = std::move(board);
			const auto sunLight = std::ranges::find(set->lights, set->sun.light, &ShadowLight::light);
			for (std::uint32_t i = 0; i < transforms; ++i) {
				if (!moved[i])
					continue;
				set->sun.refit[i] = true;
				set->sun.fitted[i] = fitted[i];
				set->sun.descriptors[i].lightTransform = refitted[i];
				if (sunLight != set->lights.end() && i < sunLight->descriptors.size())
					sunLight->descriptors[i].lightTransform = refitted[i];
			}
			return set;
		}
	}

	void AdoptSet(std::shared_ptr<const LightSet> a_set)
	{
		adopted = Drawn(std::move(a_set));
	}

	const LightSet* RenderSet()
	{
		return adopted.get();
	}

	const CasterBoards* AdoptedBoards()
	{
		if (Scene::FrameView::InGameHalf() || !adopted || !adopted->boards.views || !::FrameAnchors::IsRenderOwner())
			return nullptr;
		return &adopted->boards;
	}
}
