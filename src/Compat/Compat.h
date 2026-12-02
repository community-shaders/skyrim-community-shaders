#pragma once

#include <array>
#include <cstdint>
#include <span>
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

	/**
	 * @brief The mods that use the Havok world from their own hooks or threads and were not checked against a Havok step beside the
	 * main passes (U-H3, havok-design.md). While one is loaded, CS_HAVOK_SPLIT=async acts as queue; CS_HAVOK_ASYNC_BLOCK replaces
	 * the list.
	 */
	std::span<const Mod> HavokAsyncBlock();
}
