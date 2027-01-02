#pragma once

#include "Feature.h"
#include "I18n/I18n.h"
#include "Utils/Setting.h"
#include "Vram/Target.h"

/**
 * @brief Sets the video memory target (Vram/Target.h) and keeps to it by unloading buffered cells.
 *
 * The engine unloads the cells it buffers only when a buffer overflows, on `pcb`, or when its own heap runs out, never for VRAM. Over the
 * threshold this feature unloads a few at a time, then runs `pcb`'s purge so their models and textures go at once. It runs on the main
 * thread after Main::Update's frame jobs, where nothing else touches the cells.
 */
struct VRAMBudget : Feature
{
	VRAMBudget();

	virtual inline std::string GetName() override { return "VRAM Budget"; }
	virtual std::string GetDisplayName() override { return T("feature.vram_budget.name", "VRAM Budget"); }
	virtual inline std::string GetShortName() override { return "VRAMBudget"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.vram_budget.description", "Keeps VRAM use under a share of the GPU's budget: above it, unloads cells the game keeps cached, and Texture Streaming gives up detail."),
			{ T("feature.vram_budget.key_feature_1", "Unloads cached cells a few at a time, the farthest first, until VRAM use is back under the threshold"),
				T("feature.vram_budget.key_feature_2", "Never touches the cells around the player or the current interior"),
				T("feature.vram_budget.key_feature_3", "In interiors, also unloads the invisible distant land once the exterior cells are gone") } };
	}

	virtual bool IsCore() const override { return true; }
	/** @brief On although a pre-release core feature: Texture Streaming and the memory pools keep to the target it sets. */
	virtual bool IsDisabledByDefault() const override { return false; }

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual void PostPostLoad() override;

	/** @brief Main thread, once the frame's jobs are done. Runs Tick four times a second. */
	void OnFrameJobsDone();

	struct Settings
	{
		CS::Setting<float> ThresholdPercent = org::services::memory::BudgetTarget::kDefaultPercent;  // at 100, cells are never unloaded
	};

	Settings settings;

private:
	/** @brief Samples VRAM use, and takes the next step if it is over. */
	void Tick();

	/** @brief Unloads some cells, or takes the step that has to come first, and returns the cells unloaded: 0 with o_what empty when another
	 * thread took hold of the cells meanwhile, and nothing when none are left. */
	std::optional<std::uint32_t> Unload(RE::TES* a_tes, std::string& o_what);

	/** @brief The cells that are safe to unload now, in the order they should go, at most a step's worth. */
	std::vector<RE::TESObjectCELL*> PickVictims(RE::TES* a_tes) const;

	/** @brief Updates usage and budget; false when the driver gives none. */
	bool Sample();

	/**
	 * @brief Whether the engine unloads the place the player leaves before a load brings in the next one. It does so with
	 * bPreemptivelyUnloadCells on, for interiors with more references than iLargeIntRefCount. Off, both are as the game's files say.
	 */
	void SetUnloadBeforeLoads(bool a_tight);

	/** @brief As the game's files have them. */
	struct IniLoadSettings
	{
		bool preempt;
		std::int32_t references;
	};
	std::optional<IniLoadSettings> iniLoadSettings;
	bool unloadsBeforeLoads = false;

	std::int64_t nextTick = 0;
	std::int64_t purgeAt = 0;                // when to purge again what the render graph still held at the last step; 0 without one
	RE::TESObjectCELL* emptiedIn = nullptr;  // the interior whose stay already ran pcb or unloaded the distant land

	// Read by the menu.
	std::atomic<std::uint64_t> usage = 0;
	std::atomic<std::uint64_t> budget = 0;
	std::atomic<std::uint32_t> cellsUnloaded = 0;
	std::atomic<bool> exhausted = false;  // over budget with nothing left to unload
};
