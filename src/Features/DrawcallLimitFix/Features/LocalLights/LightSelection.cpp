#include "Features/DrawcallLimitFix/Features/LocalLights/LightSelection.h"
#include "Diagnostics/Capture/Rows.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LocalShadowCandidates.h"
#include "Globals.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <cmath>

namespace DCLF
{
	namespace
	{
		using Engine::At;
		using Engine::Global;

		constexpr std::size_t kPortalEntry = 0x30190;   // A culling process's portal-graph entry.
		constexpr std::size_t kShadowMapCount = 0x140;  // BSShadowLight's descriptors in use.

		RE::ShadowSceneNode* SceneNode() { return Global<RE::ShadowSceneNode*>(Engine::Address::kShadowSceneNode); }
		const RE::NiCamera* WorldCamera()
		{
			const auto* graph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
			return graph ? At<const RE::NiCamera*>(graph, 0x128) : nullptr;
		}
	}

	LightSelection& LightSelection::Get()
	{
		static LightSelection instance;
		return instance;
	}

	bool LightSelection::SharesRoomWithCamera(const RE::BSShadowLight* a_light)
	{
		// The engine's own check.
		auto* light = const_cast<RE::BSShadowLight*>(a_light);
		const auto& descriptors = light->GetRuntimeData().shadowmapDescriptors;
		const auto* process = descriptors.empty() ? nullptr : descriptors[0].cullingProcess;
		if (!process || !At<const void*>(process, kPortalEntry))
			return false;
		auto& portals = PortalViews::Get();
		auto& rooms = lightRooms[a_light];
		portals.WalkLight(a_light, rooms);
		return portals.SharesRoom(rooms);
	}

	std::span<const void* const> LightSelection::StrictRooms(const RE::BSLight* a_light) const
	{
		const auto kept = std::ranges::find_if(frame.locals, [&](const Selected& a_selected) { return a_selected.light == a_light; });
		if (kept == frame.locals.end() || kept->portalWalk != PortalViews::kLightWalked)
			return {};
		return lightRooms.at(kept->light).rooms;
	}

	const LightSelection::Frame* LightSelection::Current(std::uint32_t a_sceneFrame) const
	{
		return frame.valid && frame.sceneFrame == a_sceneFrame ? &frame : nullptr;
	}

	void LightSelection::Select()
	{
		const std::uint32_t sceneFrame = Scene::FrameView::Get().SceneStep();
		frame = {};
		frame.sceneFrame = sceneFrame;
		static std::uint64_t selections = 0;
		frame.serial = ++selections;
		auto* node = SceneNode();
		const auto* camera = WorldCamera();
		if (!node || !camera)
			return;
		auto& runtime = node->GetRuntimeData();
		// Forget the lights that left the scene first: a new light can get a freed one's address and would inherit its rooms.
		const auto gone = [&](const auto& a_entry) {
			return a_entry.first != runtime.sunShadowDirLight &&
			       std::none_of(runtime.activeShadowLights.begin(), runtime.activeShadowLights.end(), [&](const auto& a_pointer) { return a_pointer.get() == a_entry.first; });
		};
		std::erase_if(focusFlags, gone);
		std::erase_if(lightRooms, gone);
		std::uint32_t kept = 0, slot = 0, mask = 0;
		// The engine's AE 415041.
		const bool focusOn = Global<std::uint8_t>(Engine::Address::kFocusShadows) != 0 && Global<std::uint32_t>(Engine::Address::kFocusTargetCount) != 0;
		bool focusFound = false;
		if (!Global<std::uint8_t>(Engine::Address::kSunOff) && runtime.sunShadowDirLight) {
			frame.sun = runtime.sunShadowDirLight;
			frame.sunSlots = At<std::uint32_t>(frame.sun, kShadowMapCount);
			frame.slots.assign(frame.sunSlots, frame.sun);
			kept = 1;
			slot = frame.sunSlots;
			mask = 1;
			focusFlags[frame.sun] = focusOn;
			if (focusOn) {
				focusFound = true;
				lastFocusHost = nullptr;
			}
		}
		// Last frame's host keeps the role while it is a candidate. The engine's loop, odd as it is.
		if (focusOn && !focusFound) {
			for (const auto& pointer : runtime.activeShadowLights) {
				if (const auto* light = pointer.get()) {
					focusFound = light == lastFocusHost && !focusFound;
					focusFlags[light] = focusFound;
					const_cast<RE::BSShadowLight*>(light)->GetRuntimeData().drawFocusShadows = focusFound;
				}
			}
		}
		lastFocusHost = nullptr;
		const bool history = ::Diagnostics::Capture::Rows::Active();
		std::vector<Candidate> noted;
		struct Weighed
		{
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t order = 0;
			bool seen = false;             // the game camera sees it
			float offView = 0.0f;          // radians between the game camera's view direction and the light's sphere
			std::uint32_t rotation = ~0u;  // its place in Light Limit Fix's rotation, ~0u for none
		};
		const auto& r = camera->world.rotate.entry;
		const auto& eye = camera->world.translate;
		const float forward[3] = { r[0][0], r[1][0], r[2][0] };
		std::vector<Weighed> candidates;
		std::uint32_t order = 0;
		for (const auto& pointer : runtime.activeShadowLights) {
			const auto* light = pointer.get();
			const std::uint32_t index = order++;
			if (!light)
				continue;
			auto* shadowLight = const_cast<RE::BSShadowLight*>(light);
			// The game's one directional shadow light is the sun, which is not in this list. Only a plugin could add another.
			if (shadowLight->GetIsDirectionalLight()) {
				static Util::ReasonLog s_refused("[DCLF] a shadow light is left out", spdlog::level::warn);
				(void)s_refused.Report("a second directional light, which another plugin added");
				frame.refused.push_back(light);
				Features::Shadows::Native::ReleaseLight(*shadowLight);
				continue;
			}
			bool seen = false;
			if (!Features::Shadows::Native::UpdateLightCamera(*shadowLight, *camera, &seen)) {
				if (history)
					noted.push_back({ light, "failed its own tests", false, false, 0, index });
				frame.refused.push_back(light);
				Features::Shadows::Native::ReleaseLight(*shadowLight);
				continue;
			}
			float offView = 0.0f;
			if (const auto* niLight = light->light.get(); niLight && !seen) {
				const auto& p = niLight->world.translate;
				const float d[3] = { p.x - eye.x, p.y - eye.y, p.z - eye.z };
				const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				const float radius = const_cast<RE::NiLight*>(niLight)->GetLightRuntimeData().radius.x;
				if (distance > radius && distance > 0.0f) {
					const float cosine = std::clamp((d[0] * forward[0] + d[1] * forward[1] + d[2] * forward[2]) / distance, -1.0f, 1.0f);
					offView = std::max(0.0f, std::acos(cosine) - std::asin(radius / distance));
				}
			}
			candidates.push_back({ light, index, seen, offView });
		}
		// Light Limit Fix's rotation, as the render thread last published it, leads.
		if (const auto rotation = globals::features::lightLimitFix.LocalShadowRotation()) {
			for (auto& candidate : candidates)
				if (const auto it = std::ranges::find(*rotation, candidate.light); it != rotation->end())
					candidate.rotation = static_cast<std::uint32_t>(it - rotation->begin());
		}
		std::ranges::stable_sort(candidates, [](const Weighed& a_left, const Weighed& a_right) {
			if (a_left.rotation != a_right.rotation)
				return a_left.rotation < a_right.rotation;
			return a_left.seen != a_right.seen ? a_left.seen : a_left.offView < a_right.offView;
		});
		// Last frame's host gives the role up once the camera doesn't see it or shares no room with it, so that a spot light in view can take it
		// below. This walk of the host is never committed, and the loop walks it again in its turn.
		if (focusFound && !frame.sun)
			focusFound = std::ranges::any_of(candidates, [&](const Weighed& a_candidate) {
				return a_candidate.seen && focusFlags[a_candidate.light] && SharesRoomWithCamera(a_candidate.light);
			});
		for (const auto& candidate : candidates) {
			auto* shadowLight = const_cast<RE::BSShadowLight*>(candidate.light);
			const bool underLimit = kept < LocalShadowCandidates::kMax;
			const bool shares = underLimit && SharesRoomWithCamera(candidate.light);
			if (history)
				noted.push_back({ candidate.light, !underLimit ? "past the candidates' limit" : !shares    ? "no room shared" :
																							candidate.seen ? "kept as a candidate (seen)" :
																											 "kept as a candidate (unseen)",
					underLimit, shares, slot, candidate.order });
			if (underLimit && !shares)
				frame.refused.push_back(candidate.light);
			if (!shares) {
				Features::Shadows::Native::ReleaseLight(*shadowLight);
				continue;
			}
			// The engine walks a kept light here (AE 106342), which leaves the walk's edge flags on the shapes.
			PortalViews::Get().CommitLightWalk();
			const auto& rooms = lightRooms.at(shadowLight);
			if (rooms.context)
				frame.strictContexts.push_back(rooms.context);
			frame.locals.push_back({ shadowLight, slot, mask, rooms.context ? static_cast<std::uint32_t>(frame.strictContexts.size()) : 0u, rooms.walk, candidate.order });
			// Without a host yet, the first spot light takes the role. The engine also gives it without focus targets, where it changes
			// nothing. Here it would, since each render's pick draws the host ahead of the other lights.
			// The engine keeps only lights its camera sees, so an unseen candidate can't be the host: no render that leaves it out would
			// draw focus shadows, though a light in view could have them.
			auto& hosts = focusFlags[shadowLight];
			hosts = focusOn && candidate.seen && (hosts || (!focusFound && shadowLight->GetIsFrustumLight()));
			if (hosts) {
				focusFound = true;
				lastFocusHost = shadowLight;
				Features::Shadows::Native::FocusHost(*shadowLight, *camera);
			} else {
				shadowLight->GetRuntimeData().drawFocusShadows = false;
			}
			Features::Shadows::Native::KeepLocal(*shadowLight, *camera);
			// The engine writes the light into one slot, but its Accumulate takes one per hemisphere. The others keep stale contents, so
			// they are null here.
			const std::uint32_t maps = At<std::uint32_t>(shadowLight, kShadowMapCount);
			const std::uint32_t taken = shadowLight->GetIsParabolicLight() && maps == 2 ? 2u : 1u;
			frame.slots.push_back(shadowLight);
			frame.slots.resize(frame.slots.size() + taken - 1, nullptr);
			slot += taken;
			++mask;
			++kept;
		}
		if (frame.sun && focusFlags[frame.sun])
			frame.focusHosts.push_back(frame.sun);
		for (const auto& selected : frame.locals)
			if (selected.light != frame.sun && focusFlags[selected.light])
				frame.focusHosts.push_back(selected.light);
		// Like the engine's, the loop above can leave two hosts, which would draw into the same focus slices. The first one keeps them.
		if (frame.focusHosts.size() > 1) {
			for (const auto* light : std::span(frame.focusHosts).subspan(1))
				const_cast<RE::BSShadowLight*>(light)->GetRuntimeData().drawFocusShadows = false;
			frame.focusHosts.resize(1);
		}
		frame.valid = true;
		if (history) {
			std::ranges::stable_sort(noted, {}, &Candidate::order);
			NoteHistory(noted);
		}
	}
}
