#include "Features/DrawcallLimitFix/Features/LocalLights/LocalShadowLights.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Features/LocalLights/NearestLights.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "RenderGraph/Native/RenderThread.h"
#include "SceneRenderer/Api/LightRecords.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "Simulation/Publication.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/ShadowCameras.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <algorithm>
#include <cstring>
#include <ranges>
#include <span>
#include <utility>

namespace DCLF
{
	namespace
	{
		using Features::Shadows::Native::LightKind;

		/** @brief The local lights of the set this render draws. */
		auto DrawnLocals()
		{
			const auto* set = Features::Shadows::Native::RenderSet();
			return (set ? std::span(set->lights) : std::span<const Features::Shadows::Native::ShadowLight>{}) |
			       std::views::filter([](const auto& a_light) { return a_light.kind != LightKind::Directional; });
		}

		using Clock = ::Simulation::Publication::Clock;

		std::shared_ptr<const PlainLights>& AdoptedPlainLights()
		{
			ThreadSide::ExpectRender("the point light table's plain lights");
			static std::shared_ptr<const PlainLights> adopted;
			return adopted;
		}

		/** @brief Blends the plain lights' positions on the bodies' clocks, so a light on an actor moves with it. Render thread. */
		::Snapshot::PresentationTrack& PlainLightTrack()
		{
			static ::Snapshot::PresentationTrack track;
			return track;
		}

		/** @brief Starts this render's blend and feeds a capture it has not seen. False when nothing blends. */
		bool SyncPlainLightTrack(const PlainLights& a_lights)
		{
			auto& track = PlainLightTrack();
			if (track.Begin(a_lights.id)) {
				for (const auto& light : a_lights.lights)
					track.Feed(light.key, static_cast<Clock>(light.clock), a_lights.times[light.clock], light.position);
				track.EndFeed();
			}
			return track.Enabled();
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
		const auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		auto* sceneNode = state ? state->shadowSceneNode[0] : nullptr;
		if (!sceneNode)
			return out;
		for (const auto& entry : sceneNode->GetRuntimeData().activeLights) {
			const auto* light = entry.get();
			const auto* niLight = light ? light->light.get() : nullptr;
			if (!niLight || light->frustrumCull == 0xFFu)
				continue;
			// The simulation's step publishes the lights it writes. The main thread's (the player's, projectiles') are read here.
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

	void LocalShadowLights::SampleVolumes(std::vector<Draws::GpuShadowVolume>& a_out)
	{
		for (const auto& light : DrawnLocals())
			for (const auto& view : light.views) {
				if (view.focus || !view.camera.valid || !light.descriptors[view.descriptor].culls)
					continue;
				// Only the first of the two plane sets: the other is for a cascade.
				const auto& cull = view.camera.cull;
				auto& out = a_out.emplace_back();
				out.masks[0] = cull.mask & 0x3Fu;
				static_assert(sizeof(cull.plane) <= sizeof(out.planes));
				std::memcpy(out.planes, cull.plane.data(), sizeof(cull.plane));
				out.maskBit = 1u << (light.maskIndex & 31);
				out.affectsLand = light.affectsLand ? 1u : 0u;
				if (light.hasNiLight) {
					std::ranges::copy(light.position, out.sphere);
					out.sphere[3] = light.radius;
				}
				out.portalContext = light.portalContext;
			}
	}

	std::uint32_t LocalShadowLights::SamplePointLights(Api::PointLight* a_out, std::uint32_t a_capacity)
	{
		std::uint32_t count = 0;
		for (const auto& light : DrawnLocals()) {
			if (count >= a_capacity || !light.hasNiLight || light.hidden)
				continue;
			auto& out = a_out[count++];
			std::ranges::copy(light.position, out.position);
			out.radius = light.radius;
			const float scale = light.fade * light.lodDimmer;
			for (std::size_t c = 0; c < 3; ++c)
				out.color[c] = scale * light.diffuse[c];
			out.shadowMaskIndex = light.maskIndex;
			out.affectsLand = light.affectsLand;
		}
		auto plain = AdoptedPlainLights();
		const bool blends = plain && SyncPlainLightTrack(*plain);
		if (!plain && !::RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			plain = CapturePlainLights(nullptr);
		if (!plain)
			return count;
		const auto place = [&](const PlainLights::Light& a_light, float (&a_position)[3]) {
			if (!blends || !PlainLightTrack().Evaluate(a_light.key, a_position))
				std::ranges::copy(a_light.position, a_position);
		};
		const auto put = [&](const PlainLights::Light& a_light) {
			auto& out = a_out[count++];
			place(a_light, out.position);
			out.radius = a_light.radius;
			std::ranges::copy(a_light.color, out.color);
			out.shadowMaskIndex = ~0u;
			out.affectsLand = a_light.affectsLand;
		};
		const std::size_t room = a_capacity - count;
		if (plain->lights.size() <= room) {
			std::ranges::for_each(plain->lights, put);
			return count;
		}
		const auto drawnEye = ::Snapshot::FrameCamera::DrawnEye();
		const float eye[3]{ drawnEye.x, drawnEye.y, drawnEye.z };
		// By the positions this render draws, as the eye is this render's.
		struct Sphere
		{
			float position[3];
			float radius;
		};
		std::vector<Sphere> spheres(plain->lights.size());
		for (std::size_t i = 0; i < spheres.size(); ++i) {
			place(plain->lights[i], spheres[i].position);
			spheres[i].radius = plain->lights[i].radius;
		}
		for (const auto index : NearestLights(std::span<const Sphere>(spheres), eye, room))
			put(plain->lights[index]);
		return count;
	}
}
