#include "Compat.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <string>

namespace Compat
{
	namespace
	{
		struct Known
		{
			std::string_view name;
			std::wstring_view dll;
		};

		// One row per Mod, in its order.
		constexpr std::array<Known, static_cast<std::size_t>(Mod::Count)> kKnown{ {
			{ "SmoothCam", L"SmoothCam.dll" },
			{ "Precision", L"Precision.dll" },
			{ "TrueHUD", L"TrueHUD.dll" },
			{ "Detection Meter", L"MaxsuDetectionMeter.dll" },
			{ "Compass Navigation Overhaul", L"CompassNavigationOverhaul.dll" },
			{ "Infinity UI", L"InfinityUI.dll" },
			{ "moreHUD", L"AHZmoreHUDPlugin.dll" },
			{ "dMenu", L"dmenu.dll" },
			{ "Better Third Person Selection", L"BetterThirdPersonSelection.dll" },
			{ "FLICK", L"FUCK.dll" },
			{ "DynDOLOD DLL", L"DynDOLOD.dll" },
			{ "Immersive Equipment Displays", L"ImmersiveEquipmentDisplays.dll" },
			{ "Simple Dual Sheath", L"SimpleDualSheath.dll" },
			{ "Open Animation Replacer", L"OpenAnimationReplacer.dll" },
			{ "Animation Motion Revolution", L"AnimationMotionRevolution.dll" },
			{ "Animation Queue Fix", L"AnimationQueueFix.dll" },
			{ "True Directional Movement", L"TrueDirectionalMovement.dll" },
			{ "NPC AI Process Position Fix", L"MaxsuAIProcessFix.dll" },
			{ "Actor Limit Fix", L"ActorLimitFix.dll" },
			{ "Skyrim Souls RE", L"SkyrimSoulsRE.dll" },
			{ "Papyrus Tweaks", L"PapyrusTweaks.dll" },
			{ "powerofthree's Tweaks", L"po3_Tweaks.dll" },
			{ "Scrambled Bugs", L"ScrambledBugs.dll" },
			{ "JContainers", L"JContainers64.dll" },
			{ "MCM Helper", L"MCMHelper.dll" },
			{ "Keyword Item Distributor", L"po3_KeywordItemDistributor.dll" },
			{ "Spell Perk Item Distributor", L"po3_SpellPerkItemDistributor.dll" },
			{ "SkyPatcher", L"SkyPatcher.dll" },
			{ "MergeMapper", L"MergeMapper.dll" },
			{ "Improved Camera SE", L"ImprovedCameraSE.dll" },
			{ "CBPC", L"cbp.dll" },
			{ "HDT-SMP", L"hdtSMP64.dll" },
			{ "Active Ragdoll", L"activeragdoll.dll" },
			{ "EVLaS", L"EVLaS.dll" },
			{ "Windswept Tree LOD", L"K747_LodWind.dll" },
			{ "SSE Display Tweaks", L"SSEDisplayTweaks.dll" },
			{ "Splashes of Storms", L"po3_SplashesOfStorms.dll" },
			{ "Moon and Stars", L"po3_MoonMod.dll" },
			{ "Flat Map Markers", L"FlatMapMarkersSSE.dll" },
			{ "Magelight UI", L"Magelight.dll" },
			{ "Prisma UI", L"PrismaUI.dll" },
			{ "CinematicClash", L"CinematicClash.dll" },
			{ "Media Keys Fix", L"MediaKeysFix.dll" },
		} };

		std::array<std::atomic<bool>, static_cast<std::size_t>(Mod::Count)> g_loaded{};
		std::atomic<bool> g_detected{ false };
	}

	void Detect()
	{
		if (g_detected.exchange(true, std::memory_order_acq_rel))
			return;
		std::string found;
		for (std::size_t i = 0; i < kKnown.size(); ++i) {
			// GetModuleHandleW matches the name without case.
			const bool loaded = ::GetModuleHandleW(std::wstring(kKnown[i].dll).c_str()) != nullptr;
			g_loaded[i].store(loaded, std::memory_order_release);
			if (loaded)
				found += (found.empty() ? "" : ", ") + std::string(kKnown[i].name);
		}
		logger::info("[Compat] known mods loaded: {}", found.empty() ? "none" : found);
	}

	bool IsLoaded(Mod a_mod)
	{
		const auto i = static_cast<std::size_t>(a_mod);
		return i < g_loaded.size() && g_loaded[i].load(std::memory_order_acquire);
	}

	std::string_view Name(Mod a_mod)
	{
		const auto i = static_cast<std::size_t>(a_mod);
		return i < kKnown.size() ? kKnown[i].name : std::string_view("unknown");
	}

	std::wstring_view Dll(Mod a_mod)
	{
		const auto i = static_cast<std::size_t>(a_mod);
		return i < kKnown.size() ? kKnown[i].dll : std::wstring_view();
	}

	std::span<const Mod> UncheckedHavokMods()
	{
		// PLANCK drives ragdolls from the physics jobs. Not listed: SmoothCam (its casts run only in the camera states' Update, inside
		// the player phase, which never runs beside the step), True Directional Movement (its one cast takes the world's read lock,
		// and its character controller writes are fields the step does not read) and Precision (its compat hooks keep its main-thread
		// and hit-job work off the step, Compat/Precision.h) (mod-compatibility.md).
		static constexpr std::array kUnchecked{ Mod::ActiveRagdoll };
		return kUnchecked;
	}
}
