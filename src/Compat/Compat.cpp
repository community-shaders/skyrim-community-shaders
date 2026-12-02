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

	std::span<const Mod> HavokAsyncBlock()
	{
		// Precision and PLANCK move bodies and drive ragdolls from their own jobs; SmoothCam casts against the world from the main
		// thread. True Directional Movement is not listed: its one cast takes the world's read lock, and its character controller
		// writes are fields the step does not read (mod-compatibility.md).
		static constexpr std::array kBlock{ Mod::Precision, Mod::ActiveRagdoll, Mod::SmoothCam };
		return kBlock;
	}
}
