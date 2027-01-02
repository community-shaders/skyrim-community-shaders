// The capture itself is in NativeCasters.cpp, next to the selection.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Diagnostics/Capture/Rows.h"
#include "Features/DrawcallLimitFix/Features/Actors/Actors.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Features/LightLimitFix.h"
#include "Globals.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/ShadowCameras.h"

#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "State.h"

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
		constexpr std::size_t kSunSplitEnd = 0x5A4;    // float[3]

		// Game side: the last set made. Render side: the one the render half adopted.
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

	/** @brief A descriptor's target, slice and light transform, without its culls. */
	static MapValues ReadMapValues(const RE::BSShadowLight::ShadowmapDescriptor& a_descriptor)
	{
		MapValues values;
		values.target = static_cast<std::int32_t>(a_descriptor.renderTarget);
		values.slice = a_descriptor.shadowmapIndex;
		static_assert(sizeof(values.lightTransform) == sizeof(a_descriptor.lightTransform));
		std::memcpy(values.lightTransform.data(), &a_descriptor.lightTransform, sizeof(values.lightTransform));
		return values;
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
		out.farFlag = SceneRenderer::Engine::At<bool>(&a_light, kFarFlag);
		out.affectsLand = a_light.affectLand;
		out.lodDimmer = a_light.lodDimmer;
		if (out.kind == LightKind::Frustum && light.GetIsFrustumLight())
			out.spotFalloff = SceneRenderer::Engine::At<float>(&a_light, kSpotFalloff);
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
			// AE 107764 projects one focus descriptor per focus target.
			const auto count = (std::min)(SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount), 4u);
			for (std::uint32_t i = 0; i < count; ++i)
				out.focus.push_back(ReadMapValues(data.focusShadowmapDescriptors[i]));
		}
		return out;
	}

	std::vector<MapValues> ReadDescriptors(const RE::BSShadowLight& a_light)
	{
		const auto& descriptors = const_cast<RE::BSShadowLight&>(a_light).GetRuntimeData().shadowmapDescriptors;
		std::vector<MapValues> out;
		out.reserve(descriptors.size());
		for (const auto& descriptor : descriptors)
			out.emplace_back(ReadMapValues(descriptor)).culls = descriptor.cullingProcess && descriptor.isEnabled;
		return out;
	}

	std::vector<ShadowLight> ReadLights(const RE::ShadowSceneNode* a_node)
	{
		std::vector<ShadowLight> lights;
		if (!a_node)
			return lights;
		const auto& casters = const_cast<RE::ShadowSceneNode*>(a_node)->GetRuntimeData().shadowLightsAccum;
		// The masks' walk: each light takes as many slots as it has maps, and one with none ends it.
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
		// SetupTechnique's FocusShadowFadeParam: each target's squared distance (the first float of its 16-byte entry) fades it out between
		// start * far^2 and far^2. Past that it is negative, as in the engine, and the mask's min() ignores the target.
		out.focusCount = (std::min)(SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount), 4u);
		if (out.focusCount) {
			const float fadeEnd = SceneRenderer::Engine::Global<float>(Address::kFocusFadeFar);
			const float start = SceneRenderer::Engine::Global<float>(Address::kFocusFadeStart);
			const float farSquared = fadeEnd * fadeEnd;
			const auto* targets = SceneRenderer::Engine::Global<const std::byte*>(SceneRenderer::Engine::Address::kFocusTargets);
			for (std::uint32_t i = 0; i < out.focusCount && targets; ++i) {
				const float distance = SceneRenderer::Engine::At<float>(targets, std::size_t(i) * 16);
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
			out.start[i] = SceneRenderer::Engine::At<float>(a_sun, kSunSplitStart + i * 4);
			out.end[i] = SceneRenderer::Engine::At<float>(a_sun, kSunSplitEnd + i * 4);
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
		/** @brief The shadow mask channel each local light took at the last render's pick. Render thread. */
		std::vector<std::pair<const RE::BSShadowLight*, std::uint32_t>> channels;

		::Diagnostics::Capture::Rows pickRows{ "lights/shadow-picks.csv", "render_frame,scene_frame,drawn,picked,light,kind,mask,x,y,z,radius,fade,slices,reason",
			"  The render side's shadow lights per render frame: candidates, which were picked and why, mask and slices (target:slice), and whether\n"
			"  DCLF drew their maps." };

		struct PickNote
		{
			const RE::BSShadowLight* light;  // a key
			bool picked;
			std::string row;  // the columns after drawn
		};
		/** @brief This render's pick for NotePicks, while a capture records. Render thread. */
		std::vector<PickNote> pickNotes;

		void AddPickNote(const ShadowLight& a_light, bool a_picked, std::string_view a_reason)
		{
			const char* kind = a_light.kind == LightKind::Directional ? "directional" : a_light.kind == LightKind::Parabolic ? "point" :
			                                                                                                                   "spot";
			std::string slices;
			for (const auto& map : a_light.descriptors)
				slices += fmt::format("{}{}:{}", slices.empty() ? "" : " ", map.target, map.slice);
			const auto& at = a_light.position;
			pickNotes.push_back({ a_light.light, a_picked, fmt::format("{},{},{},{},{:.0f},{:.0f},{:.0f},{:.0f},{:.2f},{},{}", a_picked ? 1 : 0, fmt::ptr(a_light.light), kind, a_picked && a_light.maskIndex != 0xFF ? std::to_string(a_light.maskIndex) : std::string(), at[0], at[1], at[2], a_light.radius, a_light.fade, slices, a_reason) });
		}

		/** @brief Whether the drawn view meets a_light: a spot light's frustum, a point light's sphere. */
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

		constexpr std::uint32_t kNone = ~0u;

		/** @brief A local light the drawn camera sees, and what the pick gives it. */
		struct Pick
		{
			const ShadowLight* light;
			std::uint32_t channel = kNone;  // of the shadow mask
			std::uint32_t slice = kNone;    // of kSHADOWMAPS
			const char* left = nullptr;     // why it is not drawn, or null
		};

		/**
		 * @brief Gives each pick one of a_free's bits as its a_out: the one a_wanted names if that is free, else the lowest free one. A pick
		 * gets none when a_wanted says kNone or no bit is left.
		 */
		template <class F>
		void Give(std::span<Pick> a_picks, std::uint32_t a_free, F&& a_wanted, std::uint32_t Pick::* a_out)
		{
			for (auto& pick : a_picks)
				if (const std::uint32_t wanted = a_wanted(*pick.light); wanted < 32 && (a_free & (1u << wanted))) {
					a_free &= ~(1u << wanted);
					pick.*a_out = wanted;
				}
			for (auto& pick : a_picks)
				if (pick.*a_out == kNone && a_free && a_wanted(*pick.light) != kNone) {
					pick.*a_out = static_cast<std::uint32_t>(std::countr_zero(a_free));
					a_free &= a_free - 1;
				}
		}

		/** @brief The kSHADOWMAPS slice the game half gave a_light, or kNone. */
		std::uint32_t SliceOf(const ShadowLight& a_light)
		{
			constexpr auto kShadowMaps = static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS);
			return !a_light.descriptors.empty() && a_light.descriptors[0].target == kShadowMaps ? a_light.descriptors[0].slice : kNone;
		}

		/**
		 * @brief Keeps the candidates the drawn camera sees: at most four lights with the sun, in the engine's order (activeShadowLights), or
		 * those Light Limit Fix's caster rotation picks.
		 *
		 * A light keeps its last render's mask channel while it stays kept, and a new one takes the lowest free channel. The kSHADOWMAPS slices
		 * are given out again, since the game half gave them to more lights than the target holds.
		 */
		void PickLights(LightSet& a_set, const ::Snapshot::CameraView& a_drawn)
		{
			if (!a_set.selection)
				return;
			RE::NiTransform world;
			world.rotate = a_drawn.rotation;
			world.translate = a_drawn.position;
			world.scale = 1.0f;
			DCLF::ShadowCameras::Planes planes;
			DCLF::ShadowCameras::FrustumPlanes(a_drawn.frustum, world, planes);
			const auto* sun = a_set.sun.light ? a_set.Find(a_set.sun.light) : nullptr;
			std::vector<Pick> seen;
			for (const auto& light : a_set.lights)
				if (&light != sun && (!a_drawn.valid || a_drawn.frustum.bOrtho || Sees(light, a_drawn.frustum, world, planes)))
					seen.push_back({ &light });
			std::ranges::stable_sort(seen, {}, [](const Pick& a_pick) { return a_pick.light->order; });
			const std::uint32_t room = LightSelection::kMaxLights - (sun ? 1u : 0u);
			std::size_t keep = (std::min<std::size_t>)(room, seen.size());
			const char* past = "past the limit";
			{
				std::vector<const RE::BSShadowLight*> keys, hosts, rotated;
				for (const auto& pick : seen) {
					keys.push_back(pick.light->light);
					// The focus host always draws, as in the engine: the focus marks and the masks' focus test read its focus views.
					if (pick.light->focusHost)
						hosts.push_back(pick.light->light);
				}
				// The lights Light Limit Fix's rotation picks lead, best first, and only they draw.
				if (globals::features::lightLimitFix.PickDCLFLocalShadowLights(keys, hosts, a_set.selection->refused, room, rotated)) {
					std::ranges::stable_sort(seen, {}, [&](const Pick& a_pick) { return std::ranges::find(rotated, a_pick.light->light) - rotated.begin(); });
					keep = (std::min)(rotated.size(), seen.size());
					past = "left out by the rotation";
				} else {
					// Without the rotation nothing else puts the focus host inside the limit.
					std::ranges::stable_partition(seen, [](const Pick& a_pick) { return a_pick.light->focusHost; });
				}
			}
			const std::span kept(seen.data(), keep);
			Give(
				kept, 0xFu & ~(sun && sun->maskIndex < 4 ? 1u << sun->maskIndex : 0u),
				[](const ShadowLight& a_light) {
					const auto last = std::ranges::find(channels, a_light.light, &std::pair<const RE::BSShadowLight*, std::uint32_t>::first);
					return last != channels.end() ? last->second : 32u;
				},
				&Pick::channel);
			Give(kept, a_set.freeSlices, &SliceOf, &Pick::slice);
			for (std::size_t i = 0; i < seen.size(); ++i)
				if (i >= keep)
					seen[i].left = past;
				else if (seen[i].channel == kNone || (seen[i].slice == kNone && SliceOf(*seen[i].light) != kNone))
					seen[i].left = "no mask channel or shadow map slice left";
			channels.clear();
			for (const auto& pick : seen)
				if (!pick.left)
					channels.emplace_back(pick.light->light, pick.channel);
			const bool notes = pickRows.Active();
			pickNotes.clear();
			const char* tested = !a_drawn.valid ? "picked (no drawn camera to test)" : a_drawn.frustum.bOrtho ? "picked (orthographic drawn view)" :
			                                                                                                    "picked (in the drawn frustum)";
			std::vector<ShadowLight> lights;
			for (auto& light : a_set.lights) {
				const auto pick = std::ranges::find(seen, &light, &Pick::light);
				const char* left = &light == sun ? nullptr : pick == seen.end() ? "outside the drawn frustum" :
				                                                                  pick->left;
				if (!left && &light != sun) {
					light.maskIndex = pick->channel;
					if (pick->slice != kNone) {
						const std::uint32_t from = SliceOf(light);
						const std::int32_t target = light.descriptors[0].target;
						for (auto& map : light.descriptors)
							if (map.target == target && map.slice == from)
								map.slice = pick->slice;
						for (auto& view : light.views)
							if (!view.focus && view.target == target)
								view.slice = pick->slice;
					}
				}
				if (notes)
					AddPickNote(light, !left, left ? left : &light == sun ? "the sun" :
																			tested);
				if (!left)
					lights.push_back(std::move(light));
			}
			a_set.lights = std::move(lights);
		}

		/** @brief Fits the sun's cascades to a_drawn. */
		void DrawSun(LightSet& a_set, const ::Snapshot::CameraView& a_drawn)
		{
			const auto& fitted = a_set.sunFit;
			if (!fitted || !fitted->valid || !a_set.sun.light || !a_drawn.valid || !::FrameAnchors::IsRenderOwner())
				return;
			auto board = std::make_shared<Sun::SunFrame>(FitSun(fitted->inputs, a_drawn));
			board->sceneFrame = fitted->sceneFrame;
			const auto light = std::ranges::find(a_set.lights, a_set.sun.light, &ShadowLight::light);
			const auto place = [&](std::vector<MapValues>& a_descriptors) {
				for (std::uint32_t i = 0; i < board->count && i < a_descriptors.size(); ++i)
					a_descriptors[i].lightTransform = board->transforms[i];
			};
			if (light != a_set.lights.end()) {
				place(light->descriptors);
				for (auto& view : light->views) {
					if (view.focus || view.descriptor >= board->count)
						continue;
					view.camera = board->cascades[view.descriptor];
				}
			}
			place(a_set.sun.descriptors);
			// The next update's animation rates test the cascades this render draws (ActorRate.cpp).
			Actors::PostDrawnSun(*board);
			a_set.sunFit = std::move(board);
		}

		/**
		 * @brief a_set as this render frame draws it, with the drawn camera (Snapshot::FrameCamera::View): the sun's cascades fitted to it
		 * (DrawSun) and only the candidates it sees (PickLights). Every reader of the frame reads the one copy.
		 */
		std::shared_ptr<const LightSet> Drawn(std::shared_ptr<const LightSet> a_set)
		{
			if (!a_set)
				return a_set;
			const auto& drawn = Snapshot::FrameCamera::View();
			auto set = std::make_shared<LightSet>(*a_set);
			DrawSun(*set, drawn);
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
		if (pickNotes.empty())
			return;
		const std::uint64_t renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
		const std::uint32_t step = Scene::FrameView::Get().SceneStep();
		for (const auto& note : std::exchange(pickNotes, {}))
			pickRows.Add(fmt::format("{},{},{},{}", renderFrame, step, note.picked && DrewMaps(note.light) ? 1 : 0, note.row));
	}

	const LightSet* RenderSet()
	{
		return adopted.get();
	}

	bool DrewLocalMap(const ShadowLight& a_light)
	{
		const auto& draws = SceneRenderer::IndirectDraws::Get();
		return a_light.kind != LightKind::Directional && !a_light.views.empty() && draws.DrawsShadowViews() &&
		       draws.DrewShadowSlice(a_light.views.front().target, a_light.views.front().slice);
	}

	bool DrewSunMaps()
	{
		const auto* set = RenderSet();
		return set && std::ranges::any_of(set->lights, [](const ShadowLight& a_light) {
			return a_light.kind == LightKind::Directional && !a_light.descriptors.empty() && a_light.descriptors[0].target == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM &&
			       DrewMaps(a_light.light);
		});
	}
}

namespace SceneRenderer::Api
{
	void SampleFocusTargets(ShadowFocusTargets& a_targets)
	{
		a_targets.count = 0;
		if (const auto* set = DCLF::Features::Shadows::Native::RenderSet()) {
			a_targets.count = set->focusTargetCount;
			std::ranges::copy(set->focusTargets, a_targets.targets.begin());
		}
	}
}
