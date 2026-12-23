// Samples the local shadow lights from DCLF's selection and light views. Render thread. The lights' values are
// the shadow light set's (Shadows/Native/LightSet.h), the plain lights' the game half's capture (CapturePlainLights).

#include "Features/DrawcallLimitFix/Features/LocalLights/LocalShadowLights.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Features/DrawcallLimitFix/Features/LocalLights/LocalLights.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Simulation/Publication.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/ShadowCameras.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "State.h"
#include "Utils/ThreadOwned.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <utility>

namespace DCLF
{
	namespace
	{
		using Features::Shadows::Native::ShadowLight;

		/** @brief a_light's values: the light set's in native (the set the render half adopted), else read now. Null when it is not there. */
		const ShadowLight* ValuesOf(const RE::BSShadowLight* a_light, ShadowLight& a_read)
		{
			if (const auto* set = Features::Shadows::Native::RenderSet())
				return set->Find(a_light);
			a_read = Features::Shadows::Native::ReadLight(*a_light);
			return &a_read;
		}

		using Clock = ::Simulation::Publication::Clock;

		/** @brief The plain lights the world render adopted. Render thread. */
		std::shared_ptr<const PlainLights>& AdoptedPlainLights()
		{
			static ThreadSide::OwnedBy<ThreadSide::Side::Render, std::shared_ptr<const PlainLights>> adopted("the point light table's plain lights");
			return adopted.Get();
		}

		/** @brief The plain lights' positions, so a light on an actor moves with the body, which blends on the same clocks. Render thread. */
		::Snapshot::PresentationTrack& PlainLightTrack()
		{
			static ::Snapshot::PresentationTrack track;
			return track;
		}

		/** @brief Starts this render's blend and feeds a capture it has not seen. False when nothing blends. */
		bool SyncPlainLightTrack(const PlainLights& a_lights)
		{
			namespace PresentationClock = ::Snapshot::PresentationClock;
			if (!PresentationClock::Available() || !::Snapshot::FrameCamera::Owned())
				return false;
			// The frame camera's take starts the render's presentation clocks.
			(void)::Snapshot::FrameCamera::View();
			auto& track = PlainLightTrack();
			track.BeginRender(PresentationClock::Current());
			if (!PresentationClock::Current().enabled) {
				PresentationClock::NoteHeld(PresentationClock::Held::Lights, 0);
				return false;
			}
			if (track.BeginFeed(a_lights.id + 1)) {
				for (const auto& light : a_lights.lights)
					track.Feed(light.key, static_cast<Clock>(light.clock), a_lights.times[light.clock], light.position);
				track.EndFeed();
				PresentationClock::NoteHeld(PresentationClock::Held::Lights, track.Size());
			}
			return true;
		}
	}

	std::shared_ptr<const PlainLights> LocalShadowLights::CapturePlainLights(const ::Snapshot::FrameSnapshot* a_snapshot)
	{
		const ::Snapshot::EngineReads::CaptureScope scope;
		auto out = std::make_shared<PlainLights>();
		if (a_snapshot) {
			out->id = a_snapshot->id;
			out->times[static_cast<std::size_t>(Clock::Main)] = ::Snapshot::PresentationClock::MainTime(*a_snapshot);
			if (a_snapshot->sim)
				out->times[static_cast<std::size_t>(Clock::Lane)] = ::Snapshot::PresentationClock::LaneTime(*a_snapshot->sim);
		}
		const auto* state = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
		auto* sceneNode = state ? state->shadowSceneNode[0] : nullptr;
		if (!sceneNode)
			return out;
		// ShadowSceneNode's active lights (+0x130).
		for (const auto& entry : sceneNode->GetRuntimeData().activeLights) {
			const auto* light = entry.get();
			const auto* niLight = light ? light->light.get() : nullptr;
			if (!niLight || light->frustrumCull == 0xFFu)
				continue;
			// A light the simulation's step writes takes its values from the step's record. The main thread's lights (the player's,
			// projectiles') are read here on it.
			ScenePublish::LightRecord record{};
			const bool published = ScenePublish::ReadLight(*light, record);
			if (!published) {
				const auto& data = niLight->GetLightRuntimeData();
				record = { { niLight->world.translate.x, niLight->world.translate.y, niLight->world.translate.z }, data.radius.x, data.fade,
					{ data.diffuse.red, data.diffuse.green, data.diffuse.blue }, niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden), true };
			}
			if (record.hidden)
				continue;
			auto& to = out->lights.emplace_back();
			to.key = reinterpret_cast<std::uintptr_t>(light);
			to.radius = record.radius;
			// Diffuse times the NiLight's fade times the BSLight's lodDimmer (+0x14).
			const float scale = record.fade * light->lodDimmer;
			for (std::size_t c = 0; c < 3; ++c) {
				to.position[c] = record.position[c];
				to.color[c] = scale * record.diffuse[c];
			}
			to.affectsLand = light->affectLand;
			to.clock = static_cast<std::uint8_t>(published ? Clock::Lane : Clock::Main);
		}
		return out;
	}

	void LocalShadowLights::AdoptPlainLights(std::shared_ptr<const PlainLights> a_lights)
	{
		AdoptedPlainLights() = std::move(a_lights);
	}

	LocalShadowLights LocalShadowLights::Sample()
	{
		LocalShadowLights out;
		// Each light appears once. Its volumes are the planes each descriptor's cull tests (Process2).
		const std::uint32_t sceneFrame = Scene::FrameView::Get().SceneStep();
		const auto* selection = LightSelection::Get().Current(sceneFrame);
		if (!selection)
			return out;
		for (const auto& selected : selection->locals) {
			if (selected.light == selection->sun)
				continue;
			ShadowLight read;
			const auto* values = ValuesOf(selected.light, read);
			if (!values)
				continue;
			Light sampled;
			sampled.maskBit = 1u << (selected.maskIndex & 31);
			sampled.affectsLand = values->affectsLand;
			// Gated only when the atlas holding its context was encoded.
			if (selected.portalContext && selected.portalContextIndex != ~0u && !selection->portalContexts.empty())
				sampled.portalContext = selected.portalContextIndex + 1;
			if (values->hasNiLight) {
				sampled.center[0] = values->position[0];
				sampled.center[1] = values->position[1];
				sampled.center[2] = values->position[2];
				sampled.radius = values->radius;
			}
			const auto source = values->kind == Features::Shadows::Native::LightKind::Parabolic ? Api::ShadowSource::Point : Api::ShadowSource::Spot;
			for (std::uint32_t d = 0; d < values->descriptors.size(); ++d) {
				if (!values->descriptors[d].culls)
					continue;
				Api::ShadowSourceCamera request{ selected.light, d, sceneFrame };
				const auto* view = Extensions::SourceCamera(source, request);
				if (!view)
					continue;
				Light::Volume volume;
				for (std::uint32_t q = 0; q < 6; ++q)
					volume.planes[q] = view->cull.plane[q];
				volume.masks[0] = view->cull.mask & 0x3Fu;
				sampled.volumes.push_back(volume);
			}
			out.lights.push_back(std::move(sampled));
		}
		return out;
	}

	std::uint32_t LocalShadowLights::SamplePointLights(Api::PointLight* a_out, std::uint32_t a_capacity)
	{
		std::uint32_t count = 0;
		// A shadow light's values come from the light set in native.
		const auto putShadow = [&](const RE::BSShadowLight* a_light, std::uint32_t a_maskIndex) {
			ShadowLight read;
			const auto* values = ValuesOf(a_light, read);
			if (count >= a_capacity || !values || !values->hasNiLight || values->hidden)
				return;
			auto& out = a_out[count++];
			out.position[0] = values->position[0];
			out.position[1] = values->position[1];
			out.position[2] = values->position[2];
			out.radius = values->radius;
			const float scale = values->fade * values->lodDimmer;
			out.color[0] = scale * values->diffuse[0];
			out.color[1] = scale * values->diffuse[1];
			out.color[2] = scale * values->diffuse[2];
			out.shadowMaskIndex = a_maskIndex;
			out.affectsLand = values->affectsLand;
		};
		if (const auto* selection = LightSelection::Get().Current(Scene::FrameView::Get().SceneStep()))
			for (const auto& selected : selection->locals)
				if (selected.light != selection->sun)
					putShadow(selected.light, selected.maskIndex);
		auto plain = AdoptedPlainLights();
		const bool blends = plain && SyncPlainLightTrack(*plain);
		// Without a world driver of CS's (D3D11 mode) one thread runs both sides, and the lights are read where they are used.
		if (!plain && !::RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			plain = CapturePlainLights(nullptr);
		if (!plain)
			return count;
		for (const auto& light : plain->lights) {
			if (count >= a_capacity)
				break;
			auto& out = a_out[count++];
			if (!blends || !PlainLightTrack().Evaluate(light.key, out.position))
				std::ranges::copy(light.position, out.position);
			out.radius = light.radius;
			std::ranges::copy(light.color, out.color);
			out.shadowMaskIndex = ~0u;
			out.affectsLand = light.affectsLand;
		}
		return count;
	}
}
