#pragma once

#include <cstdint>

#include <ankerl/unordered_dense.h>

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer
{
	/**
	 * @brief The DCLF set: the objects DCLF draws, by phase.
	 * An object is in a phase when it is eligible, takes part in the phase and everything the phase draws it with is ready.
	 * CommitSet decides it once a scene pass, and SetSnapshot is the copy other threads read.
	 */
	enum SetPhase : std::uint8_t
	{
		kSetMain = 1u << 0,    // the main camera's Z-prepass and colour pass
		kSetCaster = 1u << 1,  // the plain and clamped shadow views (the sun's cascades, spot lights)
		// The occlusion maps, a bit each in Api::OcclusionMap's order.
		kSetOccluderSky = 1u << 2,
		kSetOccluderPrecipitation = 1u << 3,
		kSetCasterPoint = 1u << 4,  // the paraboloid shadow views (point lights)
									// Bits 5 and 6 belong to features' views, such as the reflection and first person.
	};
	/** @brief A feature's view phase is never one of these, nor an occluder phase. */
	inline constexpr std::uint8_t kCoreSetPhases = kSetMain | kSetCaster | kSetCasterPoint;
	inline constexpr std::uint8_t kOccluderSetPhases = kSetOccluderSky | kSetOccluderPrecipitation;

	/** @brief The phase a shadow build's caster mode draws: 0 plain, 1 clamped, 2 paraboloid. */
	inline constexpr std::uint8_t SetPhaseOfMode(std::uint32_t a_mode)
	{
		return a_mode < 2 ? kSetCaster : kSetCasterPoint;
	}

	/** @brief The set for one frame, by geometry. Immutable once published. pending holds objects waiting to join, which nothing draws yet. */
	struct SetSnapshot
	{
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint8_t> phases;
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint8_t> pending;
		// What a component keeps out of the picture (Api::kVetoHold, kVetoObserve). It has no phases, and nobody else may draw it either.
		ankerl::unordered_dense::set<const RE::BSGeometry*> vetoed;
		// Roots whose kHidden bit is a component's own doing (MarkRoot). It does not hide them from the picture.
		ankerl::unordered_dense::set<const void*> ownHidden;
		std::uint32_t frame = 0;
		std::uint8_t drawn = 0;  // the phases DCLF draws this frame (a member's phases are within them)

		std::uint8_t PhasesOf(const RE::BSGeometry* a_geometry) const
		{
			const auto it = phases.find(a_geometry);
			return it != phases.end() ? it->second : std::uint8_t{ 0 };
		}
		/** @brief A member's phases, or a pending object's. */
		std::uint8_t ClaimedPhasesOf(const RE::BSGeometry* a_geometry) const
		{
			const auto phasesOf = PhasesOf(a_geometry);
			if (pending.empty())
				return phasesOf;
			const auto it = pending.find(a_geometry);
			return static_cast<std::uint8_t>(phasesOf | (it != pending.end() ? it->second : std::uint8_t{ 0 }));
		}
	};
}
