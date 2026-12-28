#include "CompatibilityIssues.h"

#include "I18n/I18n.h"
#include "Utils/Format.h"
#include "Utils/UI.h"
#include "Utils/WinApi.h"

namespace CompatibilityIssues
{
	namespace
	{
		enum class Relation
		{
			Conflicts,
			Requires,
		};

		constexpr const char* kIncompatible = "This mod is not compatible with Community Shaders. Uninstall it.";

		/** @brief A mod Community Shaders checks for, and why. */
		struct KnownMod
		{
			std::string_view displayName;
			std::string_view path;                ///< Path under Data.
			const char* skseName{ nullptr };      ///< Name registered with SKSE; finds the mod in game if its DLL was renamed.
			const char* reason{ kIncompatible };  ///< Shown to the user: why, and what to do.
			Relation relation{ Relation::Conflicts };
			std::optional<REL::Version> minimumVersion{};  ///< Oldest version that is fine. A DLL without a file version is checked in game instead of at startup.
		};

		// Compiled in rather than read from a file, which could be edited to hide a mod from the user and the log.
		constexpr std::array kKnownMods{
			KnownMod{
				.displayName = "ShaderTools",
				.path = "SKSE/Plugins/ShaderTools.dll" },
			KnownMod{
				.displayName = "SSEShaderTools",
				.path = "SKSE/Plugins/SSEShaderTools.dll" },
			KnownMod{
				.displayName = "Skyrim Upscaler",
				.path = "SKSE/Plugins/SkyrimUpscaler.dll",
				.skseName = "SkyrimUpscaler",
				.reason = "Replaced by the Upscaling feature. Uninstall it." },
			KnownMod{
				.displayName = "EVLaS",
				.path = "SKSE/Plugins/EVLaS.dll",
				.skseName = "EVLaS",
				.reason = "Replaced by the Sky Sync feature. Uninstall it." },
			KnownMod{
				.displayName = "AELAS",
				.path = "KiLoader/Plugins/AELAS.dll",
				.reason = "Replaced by the Sky Sync feature. Uninstall it." },
			KnownMod{
				.displayName = "SSE ReShade Helper",
				.path = "SKSE/Plugins/SSEReShadeHelper.dll",
				.skseName = "SSEReShadeHelper" },
			KnownMod{
				.displayName = "TAA Sharpen",
				.path = "SKSE/Plugins/TAASharpen.dll",
				.skseName = "TAASharpen" },
			KnownMod{
				.displayName = "NVIDIA Reflex Support",
				.path = "SKSE/Plugins/NVIDIA_Reflex.dll",
				.skseName = "NVIDIA_Reflex",
				.reason = "Causes lag with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "MARA",
				.path = "SKSE/Plugins/MARA.dll",
				.skseName = "MARA",
				.reason = "Causes crashes with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "Native Water Light Stabilizer",
				.path = "SKSE/Plugins/Native_Water_Light_Stabilizer.dll",
				.skseName = "Native Water Light Stabilizer",
				.reason = "Replaced by the Light Limit Fix feature. Uninstall it." },
			KnownMod{
				.displayName = "Native Water Light Stabilizer",
				.path = "SKSE/Plugins/NativeWaterLightStabilizer.dll",
				.reason = "Replaced by the Light Limit Fix feature. Uninstall it." },
			KnownMod{
				.displayName = "Horizon Fix",
				.path = "SKSE/Plugins/HorizonFix.dll",
				.skseName = "HorizonFix",
				.reason = "Replaced by the Extended Horizon feature. Uninstall it." },
			KnownMod{
				.displayName = "Dynamic Wetness",
				.path = "SKSE/Plugins/DynamicWetness.dll",
				.skseName = "DynamicWetness",
				.reason = "Breaks PBR materials with Community Shaders. Use the Wetness Effects feature instead." },
			KnownMod{
				.displayName = "Dynamic Terrain Deformation",
				.path = "SKSE/Plugins/NMN_DeformableTerrain.dll",
				.skseName = "NMN_DeformableTerrain",
				.reason = "Breaks terrain blending with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "Native Mesh Light Flicker Fix",
				.path = "SKSE/Plugins/NativeMeshLightFlickerFix.dll",
				.skseName = "Native Mesh Light Flicker Fix",
				.reason = "Breaks lighting with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "Dynamic Dripping",
				.path = "SKSE/Plugins/DripSim.dll",
				.skseName = "DripSim",
				.reason = "Breaks character rendering with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "Dynamic Dripping (rain)",
				.path = "SKSE/Plugins/DripSimRain.dll",
				.skseName = "DripSimRain",
				.reason = "Breaks character rendering with Community Shaders. Uninstall it." },
			KnownMod{
				.displayName = "SexLab",
				.path = "SKSE/Plugins/SexLabUtil.dll",
				.skseName = "SexLabUtil",
				.reason = "Causes grass stutter with Community Shaders. Use SexLab P+ instead.",
				.minimumVersion = REL::Version(2, 0, 0) },
			KnownMod{
				.displayName = "PrivateProfileRedirector",
				.path = "SKSE/Plugins/PrivateProfileRedirector.dll",
				// No skseName: it gives SKSE 0.6.3.1 as the plain number 631, which would read as older than 0.6.2.
				.reason = "Older versions cause game freezes and lost settings with Community Shaders. Update it.",
				.minimumVersion = REL::Version(0, 6, 2) },
			KnownMod{
				.displayName = "Faster Lighting",
				.path = "SKSE/Plugins/FasterLighting.dll",
				.skseName = "FasterLighting",
				.reason = "Older versions cause visual glitches in volumetric lighting with Community Shaders. Update it.",
				.minimumVersion = REL::Version(1, 0, 6) },
			KnownMod{
				.displayName = "SSE Engine Fixes",
				.path = "SKSE/Plugins/EngineFixes.dll",
				.reason = "Required by Community Shaders. Make sure it is installed properly.",
				.relation = Relation::Requires },
			KnownMod{
				.displayName = "Faster Textures",
				.path = "SKSE/Plugins/FasterTextures.dll",
				.skseName = "FasterTextures" },
			KnownMod{
				.displayName = "Texture Downscaler",
				.path = "SKSE/Plugins/TextureDownscaler.dll",
				.skseName = "TextureDownscaler" },
		};

		std::filesystem::path GetFullPath(const KnownMod& mod)
		{
			return std::filesystem::path("Data") / mod.path;
		}

		/** @brief What a scan learned about a known mod. */
		struct Issue
		{
			const KnownMod* mod;
			bool found{ false };                    ///< False when a required mod is missing.
			std::optional<REL::Version> version{};  ///< Only read for a mod with a minimum version.
		};

		// Filled once at kPostPostLoad, before the first frame, so the menu reads it from the render thread without a lock.
		std::vector<Issue> issues;

		bool IsProblem(const Issue& issue)
		{
			const auto& minimum = issue.mod->minimumVersion;
			const bool tooOld = minimum && (!issue.version || *issue.version < *minimum);
			if (issue.mod->relation == Relation::Requires)
				return !issue.found || tooOld;
			return issue.found && (!minimum || tooOld);
		}

		/** @brief What is wrong with a mod, in English for the log. */
		std::string DescribeProblem(const Issue& issue)
		{
			const auto& mod = *issue.mod;
			if (!issue.found)
				return std::format("{} ({}) is required but did not load", mod.displayName, mod.path);
			if (mod.minimumVersion)
				return std::format("{} ({}), version {}, needs {} or newer", mod.displayName, mod.path,
					issue.version ? Util::GetFormattedVersion(*issue.version) : "unknown", Util::GetFormattedVersion(*mod.minimumVersion));
			return std::format("{} ({}) is incompatible", mod.displayName, mod.path);
		}
	}

	void ScanAtStartup(std::list<std::string>& errors)
	{
		for (const auto& mod : kKnownMods) {
			const auto path = GetFullPath(mod);
			std::error_code ec;
			Issue issue{ .mod = &mod };
			// Loaded rather than just looked for, so a DLL that is there but can't load counts as missing.
			issue.found = mod.relation == Relation::Requires ? LoadLibraryW(path.c_str()) != nullptr : std::filesystem::exists(path, ec);
			if (issue.found && mod.minimumVersion) {
				issue.version = Util::GetDllVersion(path);
				if (!issue.version)
					continue;  // The in-game check can ask SKSE for the version.
			}
			if (!IsProblem(issue))
				continue;

			logger::warn("[Compatibility] {}", DescribeProblem(issue));
			errors.push_back(std::format("Community Shaders disabled all hooks and features due to a mod compatibility issue:\n\n{} ({})\n{}", mod.displayName, mod.path, mod.reason));
		}
	}

	void ScanLoadedMods(const SKSE::LoadInterface& skse)
	{
		for (const auto& mod : kKnownMods) {
			const auto path = GetFullPath(mod);
			// Not SKSE::GetPluginInfo, which logs an error for every mod that isn't installed.
			const auto* info = mod.skseName ? skse.GetPluginInfo(mod.skseName) : nullptr;
			Issue issue{ .mod = &mod, .found = info || GetModuleHandleW(path.filename().c_str()) };
			if (issue.found && mod.minimumVersion) {
				issue.version = Util::GetDllVersion(path);
				if (!issue.version && info)
					issue.version = REL::Version::unpack(info->version);
			}
			if (!IsProblem(issue))
				continue;

			logger::warn("[Compatibility] {}", DescribeProblem(issue));
			issues.push_back(issue);
		}
	}

	size_t GetIssueCount()
	{
		return issues.size();
	}

	void DrawIssues()
	{
		for (const auto& issue : issues) {
			const auto& mod = *issue.mod;
			ImGui::Bullet();
			ImGui::SameLine();
			ImGui::TextColored(Util::Colors::GetError(), "%s", mod.displayName.data());
			if (mod.minimumVersion) {
				if (auto _tt = Util::HoverTooltipWrapper()) {
					if (issue.version)
						ImGui::Text(T("menu.issues.current_version", "Current Version: %s"), Util::GetFormattedVersion(*issue.version).c_str());
					ImGui::Text(T("menu.issues.minimum_required", "Minimum Required: %s"), Util::GetFormattedVersion(*mod.minimumVersion).c_str());
				}
			}
			Util::Text::WrappedSecondary("%s", mod.reason);
		}
	}
}
