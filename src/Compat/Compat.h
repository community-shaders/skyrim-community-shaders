#pragma once

#include <array>
#include <cstdint>
#include <string_view>

// Other SKSE mods that Community Shaders works around. Each mod CS knows is detected once by its DLL, after every SKSE plugin has
// loaded. A mod's workaround goes in its own file in this folder (docs/development/mod-compatibility.md).

namespace Compat
{
	/** @brief The mods CS knows, each detected by its DLL. */
	enum class Mod : std::uint8_t
	{
		SmoothCam,
		Precision,
		TrueHUD,
		DetectionMeter,
		CompassNavigationOverhaul,
		InfinityUI,
		MoreHUD,
		DMenu,
		BetterThirdPersonSelection,
		Flick,
		DynDOLOD,
		ImmersiveEquipmentDisplays,
		SimpleDualSheath,
		OpenAnimationReplacer,
		AnimationMotionRevolution,
		AnimationQueueFix,
		TrueDirectionalMovement,
		NpcAiProcessPositionFix,
		ActorLimitFix,
		SkyrimSoulsRE,
		PapyrusTweaks,
		PowerOfThreesTweaks,
		ScrambledBugs,
		JContainers,
		McmHelper,
		KeywordItemDistributor,
		SpellPerkItemDistributor,
		SkyPatcher,
		MergeMapper,
		ImprovedCamera,
		Cbpc,
		HdtSmp,
		ActiveRagdoll,
		Evlas,
		WindsweptTreeLod,
		DisplayTweaks,
		SplashesOfStorms,
		MoonAndStars,
		FlatMapMarkers,
		Count
	};

	/**
	 * @brief Mods that use the Havok world from their own hooks or jobs outside the main thread's player phase and are not checked
	 * against a Havok step beside the main passes (havok-design.md U-H3). While one is loaded, CS_HAVOK_SPLIT=async acts as queue.
	 * Precision adds bodies and contact listeners and patches the main loop's pre-step branch; PLANCK drives ragdolls from the
	 * physics jobs; True Directional Movement casts for its targets. SmoothCam is not listed: its casts run only in the camera
	 * states' Update, inside the player phase, which never runs beside the step (mod-compatibility.md).
	 */
	inline constexpr std::array kUncheckedHavokUsers{ Mod::Precision, Mod::ActiveRagdoll, Mod::TrueDirectionalMovement };

	/**
	 * @brief Main thread, at SKSE's kPostLoad (every SKSE plugin loaded): records which known mods are loaded and logs them.
	 * Later calls do nothing.
	 */
	void Detect();

	/** @brief Any thread: whether a_mod's DLL was loaded at Detect. False before Detect. */
	bool IsLoaded(Mod a_mod);

	/** @brief The mod's display name, for logs. */
	std::string_view Name(Mod a_mod);

	/** @brief The DLL Detect looks for. */
	std::wstring_view Dll(Mod a_mod);
}
