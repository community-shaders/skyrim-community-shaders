#pragma once

#include "Feature.h"
#include "Utils/Setting.h"

#include <filesystem>
#include <map>

struct PostProcessing;

struct PostProcessFeature
{
	virtual ~PostProcessFeature() = default;

	/// The effect's on/off. A variable of the frame revisions, bound in PostProcessing::BuildPipeline.
	CS::Setting<bool> enabled = true;
	PostProcessing* owner = nullptr;

	virtual std::string GetType() const = 0;
	virtual std::string GetDisplayName() const { return GetType(); }
	std::string name;
	virtual std::string GetDesc() const = 0;
	virtual bool DrawAfterColorGrading() const { return false; }
	virtual bool DisableInMainLoadingMenu() const { return false; }
	virtual bool IsActive() const { return enabled; }

	/// Whether this feature is visible in the menu. Hidden features (e.g. composite passes) return false.
	virtual bool IsVisible() const { return true; }

	/// Whether this feature's enabled state is automatically managed based on other features.
	virtual bool IsAutoEnabled() const { return false; }

	/// Whether this feature is experimental and should display an Experimental badge in the menu.
	virtual bool IsExperimental() const { return false; }

	/// Called each frame for auto-enabled features to update their enabled state.
	virtual void UpdateAutoEnabled() {}

	/// The settings page's recompile button was used. An effect that adapts over frames starts over.
	virtual void OnShadersRecompiled() {}
	virtual void RestoreDefaultSettings() = 0;

	virtual void LoadSettings(json& o_json) = 0;
	virtual void SaveSettings(json& o_json) = 0;
	/// Rewrites defaults that depend on the current settings; a_settings is shaped like SaveSettings output.
	virtual void ApplyContextualDefaults(json& a_settings) const { (void)a_settings; }
	/// Adds the files an exported preset must ship for these settings (path inside the preset -> source file).
	/// a_settings is shaped like SaveSettings output, but may hold only some of the settings.
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const
	{
		(void)a_settings;
		(void)a_files;
	}
	virtual void DrawSettings() = 0;

	/**
	 * @brief A short muted note explaining that Cinematic Camera drives the greyed-out settings below it.
	 * @param text Note to show; null uses the shared lens-and-focus wording.
	 */
	static void DrawCameraControlledNote(const char* text = nullptr);

	/** @brief Whether this effect has debug views; the Post Processing Debug section then adds a tab for it. */
	virtual bool HasDebugSection() const { return false; }
	/** @brief Draws this effect's debug views (cards, buffer viewers). Called inside the Debug section's tab, so it draws no heading of its own. */
	virtual void DrawDebugSection() {}
};
