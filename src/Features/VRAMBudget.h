#pragma once

#include "Feature.h"
#include "I18n/I18n.h"
#include "Vram/Target.h"

/**
 * @brief Sets the video memory target (Vram/Target.h), and keeps to it by unloading the oldest buffered cells.
 *
 * The engine keeps recently left cells loaded (`uInterior Cell Buffer`, `uExterior Cell Buffer`) and unloads them only
 * when a buffer overflows, on `pcb`, or when its own heap runs out, never for VRAM. Over the threshold this feature
 * unloads the oldest buffered cells a few at a time, then runs the engine's purge (what `pcb` runs) so their models and
 * textures are released at once. It keeps the cells the grid is about to take (around the player and ahead of its heading),
 * and after a step that frees little it waits, longer each time, since the VRAM is then held by something else. It runs on the main thread after Main::Update's frame jobs are done, where nothing else
 * touches the cells. Engine details: docs/development/skyrim-cell-buffer.md.
 */
struct VRAMBudget : Feature
{
	virtual inline std::string GetName() override { return "VRAM Budget"; }
	virtual std::string GetDisplayName() override { return T("feature.vram_budget.name", "VRAM Budget"); }
	virtual inline std::string GetShortName() override { return "VRAMBudget"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.vram_budget.description", "Keeps VRAM use under a share of the GPU's budget: above it, unloads the oldest cells the game keeps cached, and Texture Streaming gives up detail."),
			{ T("feature.vram_budget.key_feature_1", "Unloads cached cells a few at a time, oldest first, until VRAM use is back under the threshold, waiting longer after each step that frees little"),
				T("feature.vram_budget.key_feature_2", "Never touches the cells around the player, the ones ahead of a moving player, or the current interior"),
				T("feature.vram_budget.key_feature_3", "In interiors, also unloads the invisible distant land once the exterior cells are gone") } };
	}

	virtual bool IsCore() const override { return true; }
	/** @brief On by default, unlike other pre-release core features. */
	virtual bool IsDisabledByDefault() const override { return false; }

	/** @brief Draws the threshold setting and the current VRAM use. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Passes the threshold to the shared target and to DXVK's defragmentation. */
	virtual void EarlyPrepass() override;

	/** @brief Hooks Main::Update's frame-job wait, after which the controller runs. */
	virtual void PostPostLoad() override;

	/** @brief Main thread, once the frame's jobs are done: runs the controller's tick when due (four times a second). */
	void OnFrameJobsDone();

	struct Settings
	{
		float ThresholdPercent = org::services::memory::BudgetTarget::kDefaultPercent;  // Share of the driver's VRAM budget to keep to: Vram/Target.h. At 100, cells are never unloaded.
		bool DeferTextureAllocation = true;  // DXVK backs a texture without initial data at its first use. Read when the device is made.
	};

	Settings settings;

private:
	/** @brief One controller cycle, on the main thread after the frame jobs: samples VRAM use and takes the next step if it is over. */
	void Tick();

	/** @brief Main thread: unloads up to a_cells cells (or the step that has to come first), describing it in o_what (left empty
	 * when nothing is left). Returns the cells unloaded. */
	std::uint32_t Unload(RE::TES* a_tes, std::uint32_t a_cells, std::string& o_what);

	/** @brief Cells to unload, oldest first, at most a_max; only cells that are safe to unload now. */
	std::vector<RE::TESObjectCELL*> PickVictims(RE::TES* a_tes, size_t a_max) const;

	/** @brief The driver's VRAM use and budget into usage and budget; false without them. */
	bool Sample();

	/** @brief Main thread: pcb's purge (garbage, the model DB, then the texture DB), with IO paused. */
	void Purge();

	/** @brief Each tick: the player's position and its smoothed horizontal velocity, from the change since the last tick. */
	void TrackPlayer(std::int64_t a_now);

	/** @brief Each frame: logs the unloaded exterior cells that are loaded again, and whether the grid loaded them itself. */
	void TrackReturns(const RE::TES* a_tes, std::int64_t a_now);

	/** @brief Whether the grid is about to need this exterior cell: it is within a ring of the grid around the player's cell, or
	 * in the swath ahead along the player's heading that the grid sweeps in the next few seconds. */
	bool GridNeeds(const RE::TESObjectCELL* a_cell, int a_gridRadius) const;

	/** @brief The cell's offset from the player's cell, its distance and its angle off the player's heading, for the log. */
	std::string Where(const RE::TESObjectCELL* a_cell) const;

	// The player's motion (main thread).
	float playerX = 0.0f;
	float playerY = 0.0f;
	float velocityX = 0.0f;  // units a second, smoothed over the ticks
	float velocityY = 0.0f;
	std::int64_t playerAt = 0;  // steady_clock ticks of the last sample; 0 before the first

	/** @brief An exterior cell this feature unloaded, watched until it is loaded again or a while has passed. */
	struct Unloaded
	{
		RE::FormID id;
		std::int64_t at;  // steady_clock ticks
	};
	std::vector<Unloaded> unloadedCells;
	std::int64_t lastFrame = 0;

	// The controller (main thread).
	std::int64_t nextTick = 0;  // steady_clock ticks
	bool threadLogged = false;
	enum class Phase
	{
		kIdle,
		kReleasing,  // a step was taken: waiting for the render graph and the engine to let go, then purging again
		kSettling    // purged: waiting to measure the step's response
	};
	Phase phase = Phase::kIdle;
	std::int64_t phaseEnd = 0;
	double stepUsageMiB = 0.0;
	double stepExcessMiB = 0.0;  // how far the step's usage was over the target
	std::int64_t hold = 0;       // the wait after the last step that did not pay, doubled by each further one; 0 after one that paid
	std::int64_t holdUntil = 0;  // steady_clock ticks: no step before this
	std::uint32_t stepCells = 0;
	bool stepLearns = true;                          // false for a step whose drop is not per cell (pcb, the distant land)
	double mibPerCell = 64.0;                        // learnt from each step's response
	RE::TESObjectCELL* terrainUnloadedIn = nullptr;  // the interior whose stay already unloaded the distant land

	// Read by the menu.
	std::atomic<std::uint64_t> usage = 0;
	std::atomic<std::uint64_t> budget = 0;
	std::atomic<std::uint32_t> cellsUnloaded = 0;
	std::atomic<std::uint32_t> steps = 0;
	std::atomic<std::uint32_t> holds = 0;  // steps that did not pay
	std::atomic<std::uint32_t> cellsReturned = 0;        // unloaded cells loaded again within kWatch
	std::atomic<std::uint32_t> cellsReturnedByGrid = 0;  // of those, the ones first seen already in the grid
	std::atomic<float> lastStepMs = 0.0f;
	std::atomic<float> mibPerCellShown = 64.0f;
	std::atomic<bool> exhausted = false;  // over budget with nothing left to unload
};
