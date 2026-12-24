// The shadow light set's values and its hand-over from the game side to the render side (see LightSet.h). The capture itself is
// NativeCasters.cpp's, next to the selection.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunReuse.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/DrawcallLimitFix/Integrations/LightLimitFix/LocalShadowViews.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Switches.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <utility>

namespace DCLF::Features::Shadows::Native
{
	namespace
	{
		namespace Address
		{
			// The shadow settings the masks read (AE, SE).
			inline constexpr SceneRenderer::Engine::Offset kSceneShadows{ { 390933 }, { 513204 } };     // bool: the scene's shadows are on
			inline constexpr SceneRenderer::Engine::Offset kFilterMode{ { 390942 }, { 513194 } };       // std::uint32_t: the shadow filter; 2 and 3 (AE 1.7: 2-4) take the Poisson radius
			inline constexpr SceneRenderer::Engine::Offset kFilterBits{ { 390941 }, { 513193 } };       // std::uint32_t: the filter's descriptor bits (AE 1.7: the filter's number, as kFilterMode); 0 samples t3
			inline constexpr SceneRenderer::Engine::Offset kPoissonRadius{ { 391759 }, { 513773 } };    // float
			inline constexpr SceneRenderer::Engine::Offset kMapResolution{ { 415268 }, { 528318 } };    // std::uint32_t
			inline constexpr SceneRenderer::Engine::Offset kFarParam{ { 415264 }, { 528316 } };         // float: ShadowLightParam.z for a light with +0x63 set
			inline constexpr SceneRenderer::Engine::Offset kSunBiasScale{ { 391869 }, { 513809 } };     // float: AlphaTestRef.y's factor for a cascaded light
			inline constexpr SceneRenderer::Engine::Offset kSecondBiasScale{ { 391716 }, { 513749 } };  // float: AlphaTestRef.z's factor
			inline constexpr SceneRenderer::Engine::Offset kBiasScale{ { 415265 }, { 528317 } };        // float: both biases' last factor
			inline constexpr SceneRenderer::Engine::Offset kFocusFadeFar{ { 391768 }, { 513779 } };     // float: the focus shadows' fade end distance
			inline constexpr SceneRenderer::Engine::Offset kFocusFadeStart{ { 391765 }, { 513777 } };   // float: where the fade starts, as a fraction of far^2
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
			const auto count = (std::min)(SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount), 4u);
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
		out.filterMode = SceneRenderer::Engine::Global<std::uint32_t>(Address::kFilterMode);
		out.filterBits = SceneRenderer::Engine::Global<std::uint32_t>(Address::kFilterBits);
		out.sceneShadows = SceneRenderer::Engine::Global<bool>(Address::kSceneShadows);
		out.focusTargets = out.sceneShadows && SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount) != 0;
		out.poisson = SceneRenderer::Engine::Global<float>(Address::kPoissonRadius);
		out.resolution = static_cast<float>(SceneRenderer::Engine::Global<std::uint32_t>(Address::kMapResolution));
		out.farParam = SceneRenderer::Engine::Global<float>(Address::kFarParam);
		out.biasScale = SceneRenderer::Engine::Global<float>(Address::kBiasScale);
		out.sunBiasScale = SceneRenderer::Engine::Global<float>(Address::kSunBiasScale);
		out.secondBiasScale = SceneRenderer::Engine::Global<float>(Address::kSecondBiasScale);
		// SetupTechnique's FocusShadowFadeParam: each target's squared distance (the first float of its 16-byte entry) fades it out
		// between start * far^2 and far^2.
		out.focusCount = (std::min)(SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount), 4u);
		if (out.focusCount) {
			const float fadeEnd = SceneRenderer::Engine::Global<float>(Address::kFocusFadeFar);
			const float start = SceneRenderer::Engine::Global<float>(Address::kFocusFadeStart);
			const float farSquared = fadeEnd * fadeEnd;
			const auto* targets = SceneRenderer::Engine::Global<const std::byte*>(SceneRenderer::Engine::Address::kFocusTargets);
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
		namespace History = DCLF::Features::Portals::History;

		/** @brief Render thread: the shadow mask channel each local light took at the last render's pick. */
		std::vector<std::pair<const RE::BSShadowLight*, std::uint32_t>> channels;

		/** @brief Render thread, while a capture records: this render's pick, every candidate with its reason, for NotePicks. */
		std::vector<History::ShadowPick> pickNotes;

		History::ShadowPick PickNote(const ShadowLight& a_light, bool a_picked, std::string a_reason)
		{
			History::ShadowPick pick;
			pick.light = a_light.light;
			pick.kind = a_light.kind == LightKind::Directional ? "directional" : a_light.kind == LightKind::Parabolic ? "point" :
			                                                                                                            "spot";
			pick.picked = a_picked;
			pick.maskIndex = a_picked ? a_light.maskIndex : 0xFF;
			pick.reason = std::move(a_reason);
			pick.position = a_light.position;
			pick.radius = a_light.radius;
			pick.fade = a_light.fade;
			for (const auto& map : a_light.descriptors)
				pick.slices += fmt::format("{}{}:{}", pick.slices.empty() ? "" : " ", map.target, map.slice);
			return pick;
		}

		/** @brief Whether the drawn view (a_frustum, a_world, a_planes) meets a_light: a spot light's frustum, a point light's sphere. */
		bool Sees(const ShadowLight& a_light, const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world, const DCLF::ShadowCameras::Planes& a_planes)
		{
			switch (a_light.kind) {
			case LightKind::Directional:
				return true;
			case LightKind::Parabolic:
				{
					const float centre[3] = { a_light.position[0], a_light.position[1], a_light.position[2] };
					return a_light.hasNiLight && DCLF::ShadowCameras::SphereInside(centre, a_light.radius, a_planes);
				}
			default:
				return a_light.hasCamera && DCLF::ShadowCameras::FrustaIntersect(a_frustum, a_world, a_light.cameraFrustum, a_light.cameraWorld);
			}
		}

		/** @brief Under CS_DCLF_STATS: renders whose drawn view met a spot light the candidates' cap left out, and renders whose drawn view saw more lights than the masks hold. */
		void CountPick(const LightSelection::Frame& a_selection, const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world, bool a_overflow,
			bool a_unseen)
		{
			static const bool on = ::Switches::On("CS_DCLF_STATS");
			if (!on)
				return;
			static std::uint32_t renders = 0, missed = 0, overflow = 0, unseen = 0;
			bool any = false;
			for (const auto& spot : a_selection.missedSpots)
				any = any || DCLF::ShadowCameras::FrustaIntersect(a_frustum, a_world, spot.frustum, spot.world);
			missed += any ? 1u : 0u;
			overflow += a_overflow ? 1u : 0u;
			unseen += a_unseen ? 1u : 0u;
			if (++renders < 600)
				return;
			logger::info("[DCLF] shadow light pick: {} of {} renders drew a view that meets a spot light with no shadow map (left out of the candidates); {} saw more lights than the masks hold; {} kept a light the game camera did not see",
				missed, renders, overflow, unseen);
			renders = missed = overflow = unseen = 0;
		}

		/**
		 * @brief The candidates of a_set the drawn camera sees: at most four lights with the sun, in the engine's order (activeShadowLights),
		 * or those Light Limit Fix's caster rotation picks while its local shadow cache is on (PickRotatedShadowLights). A light the
		 * rotation leaves out keeps its cached map. The rest are dropped from the set, the selection's board and the view list. A light
		 * keeps the mask channel it had at the last render while it stays kept; a newly kept light takes the lowest free channel. The local lights' kSHADOWMAPS slices are given out
		 * again, since the game half gave its slices to more lights than the target holds.
		 */
		void PickLights(LightSet& a_set, const ::Snapshot::CameraView& a_drawn)
		{
			const auto* selection = static_cast<const LightSelection::Frame*>(a_set.boards.selection.get());
			if (!selection || !a_set.boards.views)
				return;
			RE::NiTransform world;
			world.rotate = a_drawn.rotation;
			world.translate = a_drawn.position;
			world.scale = 1.0f;
			DCLF::ShadowCameras::Planes planes;
			DCLF::ShadowCameras::FrustumPlanes(a_drawn.frustum, world, planes);
			const auto* sun = a_set.sun.light ? a_set.Find(a_set.sun.light) : nullptr;
			std::vector<const ShadowLight*> seen;
			for (const auto& light : a_set.lights)
				if (&light != sun && (!a_drawn.valid || a_drawn.frustum.bOrtho || Sees(light, a_drawn.frustum, world, planes)))
					seen.push_back(&light);
			std::ranges::stable_sort(seen, {}, &ShadowLight::order);
			const std::uint32_t room = LightSelection::kMaxLights - (sun ? 1u : 0u);
			const bool overflow = seen.size() > room;
			// Light Limit Fix's rotation: the lights it picks lead, best first, and only they draw.
			std::size_t keep = room;
			std::vector<const RE::BSShadowLight*> seenKeys, rotated;
			seenKeys.reserve(seen.size());
			for (const auto* light : seen)
				seenKeys.push_back(light->light);
			// The focus host the game half chose draws, as the engine's host is always among the lights it lets draw: the focus marks
			// and the masks' focus test read its focus views.
			std::vector<const RE::BSShadowLight*> hosts;
			for (const auto* host : selection->focusHosts)
				if (host != selection->sun && std::ranges::find(seenKeys, host) != seenKeys.end())
					hosts.push_back(host);
			const bool rotation = Integrations::LightLimitFix::PickRotatedShadowLights(seenKeys, hosts, selection->refused, room, rotated);
			if (rotation) {
				std::ranges::stable_partition(seen, [&](const ShadowLight* a_light) { return std::ranges::find(rotated, a_light->light) != rotated.end(); });
				std::stable_sort(seen.begin(), seen.begin() + static_cast<std::ptrdiff_t>(rotated.size()), [&](const ShadowLight* a_left, const ShadowLight* a_right) {
					return std::ranges::find(rotated, a_left->light) < std::ranges::find(rotated, a_right->light);
				});
				keep = rotated.size();
			}
			// Keys, not pointers: the drop below moves the set's lights.
			std::vector<const RE::BSShadowLight*> inView, pastLimit;
			for (std::size_t i = 0; i < seen.size(); ++i)
				(i < keep ? inView : pastLimit).push_back(seen[i]->light);
			if (seen.size() > keep)
				seen.resize(keep);
			if (a_drawn.valid) {
				const bool unseen = std::ranges::any_of(seen, [&](const ShadowLight* a_light) {
					const auto kept = std::ranges::find(selection->locals, a_light->light, &LightSelection::Selected::light);
					return kept != selection->locals.end() && !kept->seen;
				});
				CountPick(*selection, a_drawn.frustum, world, overflow, unseen);
			}
			// The mask channels: the sun's stays, the kept lights keep theirs, the new ones take the lowest free.
			std::vector<std::pair<const RE::BSShadowLight*, std::uint32_t>> picked;
			std::uint32_t usedChannels = sun && sun->maskIndex < 4 ? 1u << sun->maskIndex : 0u;
			for (const auto* light : seen)
				if (const auto last = std::ranges::find(channels, light->light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first);
					last != channels.end() && !(usedChannels & (1u << last->second))) {
					usedChannels |= 1u << last->second;
					picked.emplace_back(light->light, last->second);
				}
			for (const auto* light : seen) {
				if (std::ranges::find(picked, light->light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first) != picked.end())
					continue;
				const auto channel = static_cast<std::uint32_t>(std::countr_zero(~usedChannels & 0xFu));
				if (channel >= 4)
					continue;
				usedChannels |= 1u << channel;
				picked.emplace_back(light->light, channel);
			}
			// The slices: a light keeps its own when it is free and no other kept light has it.
			constexpr auto kShadowMaps = static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS);
			const auto sliceOf = [&](const ShadowLight& a_light) {
				return !a_light.descriptors.empty() && a_light.descriptors[0].target == kShadowMaps ? a_light.descriptors[0].slice : ~0u;
			};
			std::vector<std::pair<const RE::BSShadowLight*, std::uint32_t>> slices;  // a picked light that draws into kSHADOWMAPS: its new slice
			std::uint32_t usedSlices = 0;
			for (const auto* light : seen)
				if (const auto slice = sliceOf(*light); slice < 32 && (a_set.freeSlices & (1u << slice)) && !(usedSlices & (1u << slice))) {
					usedSlices |= 1u << slice;
					slices.emplace_back(light->light, slice);
				}
			for (const auto* light : seen) {
				if (sliceOf(*light) == ~0u || std::ranges::find(slices, light->light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first) != slices.end())
					continue;
				const std::uint32_t free = a_set.freeSlices & ~usedSlices;
				if (!free) {
					// No slice left: the light is not drawn.
					std::erase_if(picked, [&](const auto& a_entry) { return a_entry.first == light->light; });
					continue;
				}
				const auto slice = static_cast<std::uint32_t>(std::countr_zero(free));
				usedSlices |= 1u << slice;
				slices.emplace_back(light->light, slice);
			}
			channels = picked;
			const auto pickOf = [&](const RE::BSShadowLight* a_light) {
				return std::ranges::find(picked, a_light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first);
			};
			auto views = std::make_shared<ShadowViews>(*a_set.boards.views);
			auto frame = std::make_shared<LightSelection::Frame>(*selection);
			const bool notes = History::Active();
			pickNotes.clear();
			const char* tested = !a_drawn.valid ? "picked (no drawn camera to test)" : a_drawn.frustum.bOrtho ? "picked (orthographic drawn view)" :
			                                                                                                    "picked (in the drawn frustum)";
			for (auto it = a_set.lights.begin(); it != a_set.lights.end();) {
				if (&*it == sun) {
					if (notes)
						pickNotes.push_back(PickNote(*it, true, "the sun"));
					++it;
					continue;
				}
				const auto pick = pickOf(it->light);
				if (pick == picked.end()) {
					if (notes) {
						const bool met = std::ranges::find(inView, it->light) != inView.end();
						const bool past = std::ranges::find(pastLimit, it->light) != pastLimit.end();
						const char* pastReason = rotation ? "left out by the rotation" : "past the limit";
						pickNotes.push_back(PickNote(*it, false, !met && !past ? "outside the drawn frustum" : past ? pastReason :
																													  "no mask channel or shadow map slice left"));
					}
					views->DropLight(it->light);
					it = a_set.lights.erase(it);
					sun = a_set.sun.light ? a_set.Find(a_set.sun.light) : nullptr;
					continue;
				}
				it->maskIndex = pick->second;
				const std::uint32_t from = sliceOf(*it);
				if (const auto slice = std::ranges::find(slices, it->light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first);
					slice != slices.end() && slice->second != from) {
					for (auto& descriptor : it->descriptors)
						if (descriptor.target == kShadowMaps && descriptor.slice == from)
							descriptor.slice = slice->second;
					for (auto& draw : it->draws)
						if (draw.target == kShadowMaps && draw.slice == from)
							draw.slice = slice->second;
					views->MoveSlice(it->light, from, slice->second);
				}
				if (notes)
					pickNotes.push_back(PickNote(*it, true, tested));
				++it;
			}
			std::erase_if(frame->locals, [&](const LightSelection::Selected& a_selected) { return a_selected.light != frame->sun && pickOf(a_selected.light) == picked.end(); });
			for (auto& selected : frame->locals)
				if (const auto pick = pickOf(selected.light); pick != picked.end())
					selected.maskIndex = pick->second;
			std::erase_if(frame->focusHosts, [&](const RE::BSShadowLight* a_host) { return a_host != frame->sun && pickOf(a_host) == picked.end(); });
			for (auto& slot : frame->slots)
				if (slot && slot != frame->sun && pickOf(slot) == picked.end())
					slot = nullptr;
			a_set.boards.views = std::move(views);
			a_set.boards.selection = std::move(frame);
		}

		/**
		 * @brief a_set as this render frame draws it. The render side draws with its own camera (Snapshot::FrameCamera::View),
		 * which late look and the presentation blend move away from the camera the game half fitted the sun's cascades to. The copy
		 * carries the cascades refitted to the drawn camera (RefitSun): the board the maps, the caster culls and the colour pass read,
		 * and the light transforms the masks, Deferred and volumetric lighting read. A far cascade whose map is reused has the camera and
		 * transform the map was drawn with instead, and is not drawn (ReuseSun). Of the candidates it keeps those the
		 * drawn camera sees (PickLights). Every reader of the frame reads the one copy.
		 */
		std::shared_ptr<const LightSet> Drawn(std::shared_ptr<const LightSet> a_set)
		{
			if (!a_set)
				return a_set;
			const auto& drawn = Snapshot::FrameCamera::View();
			std::shared_ptr<LightSet> set;
			if (a_set->boards.sun && a_set->boards.sun->fit.valid && a_set->sun.light && ::FrameAnchors::IsRenderOwner()) {
				CascadeTransforms fitted{};
				const auto transforms = static_cast<std::uint32_t>((std::min)(a_set->sun.descriptors.size(), fitted.size()));
				for (std::uint32_t i = 0; i < transforms; ++i)
					fitted[i] = a_set->sun.descriptors[i].lightTransform;
				auto board = std::make_shared<Sun::SunFrame>();
				CascadeTransforms refitted{};
				std::array<bool, 3> moved{};
				const bool refit = RefitSun(*a_set->boards.sun, drawn, fitted, transforms, *board, refitted, moved);
				if (!refit)
					*board = *a_set->boards.sun;
				SunReuse reuse;
				if (a_set->Find(a_set->sun.light))
					reuse = ReuseSun(a_set->sun.light, drawn, *board, refitted, transforms);
				else
					ForgetSunMaps();
				if (refit || reuse.Any()) {
					// The next update's animation stamp tests the cascades this render draws (ActorRate.cpp).
					Actors::PostDrawnSun(*board);
					set = std::make_shared<LightSet>(*a_set);
					set->boards.sun = std::move(board);
					const auto sunLight = std::ranges::find(set->lights, set->sun.light, &ShadowLight::light);
					for (std::uint32_t i = 0; i < transforms; ++i) {
						if (!moved[i] && !reuse.placed[i] && !reuse.reused[i])
							continue;
						set->sun.refit[i] = true;
						set->sun.fitted[i] = fitted[i];
						set->sun.descriptors[i].lightTransform = refitted[i];
						if (sunLight != set->lights.end() && i < sunLight->descriptors.size())
							sunLight->descriptors[i].lightTransform = refitted[i];
					}
					set->sun.reused = reuse.reused;
					using T = RE::RENDER_TARGETS_DEPTHSTENCIL;
					if (sunLight != set->lights.end())
						for (auto& draw : sunLight->draws)
							draw.reused = (draw.target == T::kSHADOWMAPS_ESRAM || draw.target == T::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM) &&
							              draw.slice < reuse.reused.size() && reuse.reused[draw.slice];
				}
			} else {
				ForgetSunMaps();
			}
			if (!set)
				set = std::make_shared<LightSet>(*a_set);
			PickLights(*set, drawn);
			return set;
		}
	}

	void AdoptSet(std::shared_ptr<const LightSet> a_set)
	{
		adopted = Drawn(std::move(a_set));
	}

	void NotePicks()
	{
		// The capture's portal history: this render's pick, with whether DCLF drew each picked light's maps.
		if (pickNotes.empty() || !History::Active())
			return;
		auto notes = std::exchange(pickNotes, {});
		for (auto& note : notes)
			note.drawn = note.picked && DrewMaps(static_cast<const RE::BSShadowLight*>(note.light));
		const std::uint64_t renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
		History::NoteShadowPicks(renderFrame, Scene::FrameView::Get().SceneStep(), "render pick", notes);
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
