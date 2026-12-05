#pragma once

// File-scope helpers that LightLimitFix.cpp and LightLimitFix/LocalShadows.cpp both use.
// They blend the captured lights and actors to the render's presentation time.
// The point lights and the local shadow caster tracking read the same blend, so it lives here once.

#include "Features/LightLimitFix.h"
#include "Simulation/Publication.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"

#include <cstdint>

namespace LLFDetail
{
	/**
	* @brief Native with Motion Interpolation on: the captured lights' positions and the caster tracking's actors, blended to the render's
	* presentation time on their capture's clocks (presentation-interpolation.md section 5). A light on an actor then moves with the
	* body DCLF draws, which blends on the same clocks and pairs. Render owner.
	*/
	inline Snapshot::PresentationTrack& LightTrack()
	{
		static Snapshot::PresentationTrack track;
		return track;
	}

	// Actors are keyed apart from lights (BSLight pointers).
	inline constexpr std::uint64_t kActorKey = 1ull << 63;

	inline std::uint64_t LightKey(const RE::BSLight* a_light)
	{
		return reinterpret_cast<std::uintptr_t>(a_light);
	}

	/** @brief Starts this render's blend and feeds a capture it has not seen. False when nothing blends. */
	inline bool SyncLightTrack(const LightLimitFixLights& a_lights)
	{
		using Clock = Simulation::Publication::Clock;
		if (!Snapshot::PresentationClock::Available() || !Snapshot::FrameCamera::Owned())
			return false;
		// The frame camera's take starts the render's presentation clocks.
		(void)Snapshot::FrameCamera::View();
		auto& track = LightTrack();
		track.BeginRender(Snapshot::PresentationClock::Current());
		// The adopted snapshot has Motion Interpolation off: the lights as captured.
		if (!Snapshot::PresentationClock::Current().enabled) {
			Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Lights, 0);
			return false;
		}
		if (track.BeginFeed(a_lights.id + 1)) {
			for (const auto& light : a_lights.lights) {
				if (light.clock >= a_lights.times.size())
					continue;
				const float position[3]{ light.position.x, light.position.y, light.position.z };
				track.Feed(LightKey(light.light), static_cast<Clock>(light.clock), a_lights.times[light.clock], position);
			}
			for (const auto& actor : a_lights.actors) {
				const auto clock = actor.player ? Clock::Main : Clock::Lane;
				const float position[3]{ actor.position.x, actor.position.y, actor.position.z };
				track.Feed(kActorKey | actor.formID, clock, a_lights.times[static_cast<std::size_t>(clock)], position);
			}
			track.EndFeed();
			Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::Lights, track.Size());
		}
		return true;
	}

	/** @brief a_key's position at the presentation time, or a_newest without a blend. */
	inline RE::NiPoint3 BlendedPosition(std::uint64_t a_key, const RE::NiPoint3& a_newest)
	{
		float position[3];
		if (!LightTrack().Evaluate(a_key, position))
			return a_newest;
		return { position[0], position[1], position[2] };
	}
}
