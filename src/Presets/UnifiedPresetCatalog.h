#pragma once

#include <d3d11.h>
#include <filesystem>
#include <future>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

#include "Features/Effects11/SceneHandoff.h"
#include "PackManifest.h"
#include "PostProcessingMode.h"
#include "PresetActivation.h"
#include "PresetCompatibility.h"
#include "Utils/FileLane.h"
#include "Utils/UI.h"

struct Feature;

/** @brief Discovers unified preset packs (Effects 11 and CS Presets payloads) plus orphan Effects 11 presets. */
class UnifiedPresetCatalog
{
public:
	/** @brief Where a pack was found: a Presets pack folder, a standalone Effects 11 preset, or the game root / Data install. */
	enum class SourceKind
	{
		UnifiedPack,
		Effects11Orphan,
		Effects11Legacy
	};

	/** @brief Pipeline a pack targets, declared by the manifest's "type" field. */
	enum class PresetType
	{
		CS,
		E11,
		Baseline
	};

	static constexpr const char* kPresetTypeKey = "type";
	/** @brief Manifest object of feature short names → disabled-at-boot (same shape as Settings "Disable at Boot"). */
	static constexpr const char* kDisableAtBootKey = "disableAtBoot";
	/** @brief Manifest object of feature short names → handed from Effects 11 back to CS scene settings (E11Handoff). */
	static constexpr const char* kSceneControlKey = "sceneControl";
	/** @brief Default relative folder inside a pack that holds enbseries.ini + enbseries/. */
	static constexpr const char* kEffects11PackSubdir = "effects11";
	/** @brief Folder inside a pack holding baseline feature overwrites, one `<FeatureShortName>.json` per feature. */
	static constexpr const char* kBaselineSubdir = "Baseline";

	/** @brief The manifest spelling of a preset type. */
	static const char* GetPresetTypeName(PresetType type);

	/** @brief A discovered pack's manifest data, backend payloads and lazily loaded artwork. */
	struct PackInfo : PackManifest
	{
		std::string id;
		/// csVersion, requiredFeatures and requiredPlugins checked against this session, refreshed by each Discover.
		PresetCompatibility::Warning compat;

		bool hasEffects11 = false;
		bool hasCSPresets = false;
		bool hasBaseline = false;
		bool hasFormEdits = false;  ///< Ships CS Editor form edits under Forms/; applied as CS content.
		/// Feature short names the pack's Baseline folder sets, sorted; empty without a baseline payload.
		std::vector<std::string> baselineFeatures;
		/// Feature short names → disabled at boot when this baseline pack is enabled (manifest disableAtBoot).
		std::unordered_map<std::string, bool> disableAtBoot;
		/// Declared type; groups the pack, while the has* payload flags still decide what Apply loads.
		std::optional<PresetType> type;
		bool valid = true;
		std::string invalidReason;

		SourceKind source = SourceKind::UnifiedPack;
		std::filesystem::path rootPath;       ///< Pack folder or library root
		std::filesystem::path effects11Root;  ///< Folder with enbseries.ini + enbseries/

		std::filesystem::path logoPath;
		std::filesystem::path coverPath;
		std::vector<std::filesystem::path> screenshotPaths;

		/** @brief Null or missing when a picture can't be read. */
		struct Artwork
		{
			winrt::com_ptr<ID3D11ShaderResourceView> logo;
			winrt::com_ptr<ID3D11ShaderResourceView> cover;
			std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> screenshots;
		};

		winrt::com_ptr<ID3D11ShaderResourceView> logoSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> coverSRV;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> screenshotSRVs;
		bool artworkLoaded = false;
		Util::FileRead<Artwork> artworkRead;

		/** @brief Grouped as E11: the declared type, else whether an Effects 11 payload was found. */
		bool IsE11() const { return type ? *type == PresetType::E11 : hasEffects11; }
		/** @brief Grouped as CS: the declared type, else whether scene files or form edits were found. */
		bool IsCS() const { return type ? *type == PresetType::CS : hasCSPresets || hasFormEdits; }
		/** @brief Ships Effects 11, CS Presets or form edits, so applying it replaces the previous such pack. */
		bool HasReplaceablePayload() const { return hasEffects11 || hasCSPresets || hasFormEdits; }
		/** @brief Grouped as Baseline: the declared type, else whether a Baseline folder was found. */
		bool IsBaseline() const { return type ? *type == PresetType::Baseline : hasBaseline; }
		/** @brief Declared Baseline without an Effects 11 payload: stacks under any pipeline and never becomes the active pack. */
		bool IsPipelineNeutral() const { return type && *type == PresetType::Baseline && !hasEffects11; }
		/** @brief Applying it makes it the active pack; every other pack only adds layers beneath or beside that one. */
		bool OwnsPipeline() const { return HasReplaceablePayload() && !IsPipelineNeutral(); }
		/** @brief Grouped under the given type. */
		bool IsType(PresetType presetType) const
		{
			switch (presetType) {
			case PresetType::E11:
				return IsE11();
			case PresetType::Baseline:
				return IsBaseline();
			default:
				return IsCS();
			}
		}
		/** @brief Whether a CS or E11 export may write into the pack: false when it is grouped only under the other one. */
		bool AcceptsExport(PresetType exportType) const
		{
			// Base settings fit any pack: CS and E11 presets carry a Baseline folder of their own.
			if (exportType == PresetType::Baseline)
				return true;
			const auto otherType = exportType == PresetType::E11 ? PresetType::CS : PresetType::E11;
			return IsType(exportType) || !IsType(otherType);
		}
		/** @brief Whether a Baseline export may merge scene settings or form edits into the pack; a CS or E11 pack keeps its own. */
		bool AcceptsBaselineLayers() const { return IsPipelineNeutral() || (!type && !HasReplaceablePayload()); }
	};

	static UnifiedPresetCatalog& GetSingleton();

	/** @brief Rescans every pack and orphan, sorted by name, releasing loaded artwork and reloading the active id.
	 *  What each pack sets is read on a worker thread afterwards (IsConflictScanDone). */
	void Discover();
	/** @brief Whether the conflict queries can answer without waiting for the worker; check it before calling them every frame. */
	bool IsConflictScanDone() const;
	/** @brief Blocks until the worker has closed every pack file; call before replacing or deleting files of an existing pack. */
	void WaitForConflictScan() const;
	/** @brief Packs from the last Discover. */
	const std::vector<PackInfo>& GetPacks() const { return packs; }

	/** @brief The applied pack's id, empty when none. */
	const std::string& GetActivePackId() const { return activePackId; }
	/** @brief The active pack's id and every enabled pipeline-neutral pack's, in load order (a later pack wins). */
	const std::vector<std::string>& GetEnabledScenePackIds() const { return enabledScenePackIds; }
	/** @brief Sets and persists the active pack id, replacing the previous active pack. */
	void SetActivePackId(const std::string& id);

	/** @brief The Effects 11 preset the active pack selects, or empty when no pack is active. */
	std::string GetActiveEffects11PresetId() const;

	/** @brief The pipeline the last applied or disabled pack chose, if any. */
	std::optional<PostProcessingMode::Mode> GetActivePipeline() const { return activePipeline; }
	/** @brief Bumped each time a pack chooses the pipeline. The user config records the revision it was
	 *  saved against, so a pack applied after the last save decides the pipeline at the next start. */
	uint32_t GetPipelineRevision() const { return pipelineRevision; }

	/** @brief Folder of the active unified pack; empty when none is active or the active preset is an orphan. */
	std::filesystem::path GetActivePackRoot() const;
	/** @brief Folders of every enabled scene pack, highest priority first: scene and form lookups keep the first match. */
	std::vector<std::filesystem::path> GetActivePackRoots() const;
	/** @brief Whether a pack's scene, form or Effects 11 payload is enabled. */
	bool IsScenePackEnabled(const std::string& id) const;
	/** @brief Enabled scene packs that set an address this pack sets differently, highest priority first. Leaves out
	 *  the active pack when applying this one would replace it. Waits for a running conflict scan. */
	std::vector<std::string> GetConflictingPacks(const std::string& id) const;
	/** @brief Whether a pack's values win over an enabled pack's: by load order, or because applying it puts it on top. */
	bool WinsOver(const std::string& id, const std::string& otherId) const;
	/** @brief Readable names of the scene settings and forms two packs set differently, cached until the next Discover.
	 *  Waits for a running conflict scan. */
	const std::vector<std::string>& GetConflictingSettings(const std::string& id, const std::string& otherId) const;

	/** @brief Resolves a UTF-8 settings path against the game directory first, then the active pack root, then the
	 *  other enabled scene packs, highest priority first.
	 *  @return The first existing candidate, or the path unchanged when none exists. */
	std::filesystem::path ResolveActivePackPath(std::string_view utf8Path) const;
	/** @brief ResolveActivePackPath for the given pack ids. Any thread. */
	static std::filesystem::path ResolvePackPath(std::string_view utf8Path, const std::string& activeId, const std::vector<std::string>& scenePackIds);

	/** @brief The pack with this id, or null. */
	PackInfo* FindPack(const std::string& id);
	const PackInfo* FindPack(const std::string& id) const;
	/** @brief The id of the pack an export under this name writes to: the sanitized name, in the spelling of the
	 *  installed pack it matches, since Windows folder names ignore case. */
	std::string GetExportPackId(const std::string& name) const;
	/** @brief Ids of the installed packs, enabled or not, that set a value rather than a deletion at an address of a
	 *  scene document. Waits for a running conflict scan.
	 *  @param relative The document's path inside a pack, which gives its scene context. */
	std::vector<std::string> GetPacksSettingValue(const std::filesystem::path& relative, const nlohmann::json& document) const;

	/** @brief Indices of packs of the given type (any when null) matching a case-insensitive name/author/description/tag search. */
	std::vector<size_t> Query(std::optional<PresetType> typeFilter, const std::string& search) const;

	/** @brief Reads a pack's logo, cover and screenshots once, on a worker; the cover stands in for a missing logo.
	 *  @return False while they are read. Call it again each frame the pack is shown. */
	bool EnsureArtwork(PackInfo& pack);
	/** @brief Drops every pack's artwork textures. */
	void ReleaseAllArtwork();

	/** @brief Applies Effects11, enables this pack's scene and form payload, and enables its Baseline overwrites.
	 *  A CS or Effects 11 pack replaces the active pack and drops the Baseline of every other such pack. A
	 *  pipeline-neutral pack stacks its scene layer beside the active pack without changing the pipeline, and a
	 *  Baseline-only pack leaves the scene packs untouched. The pack goes to the top of the load order.
	 *  @return False when nothing could be applied, or it could not be saved and will not last past this session. */
	bool ApplyPack(const std::string& id, bool saveEffects11Current = true);

	/** @brief Turns a scene pack off: removes its Baseline overwrites and reverts the boot toggles it set, switches an
	 *  Effects 11 pack's pipeline to Vanilla, and reloads the scene layer and form edits from the packs still enabled. */
	void DisablePack(const std::string& id);
	/** @brief DisablePack on the active pack. */
	void DisableActivePack();

	/** @brief Makes the best shipped default pack active and enables its Baseline the first time it becomes available
	 *  (every required feature installed) while no other preset is in use. A newly installed CS or
	 *  Effects 11 pack takes its place, or replaces the default pack in use. Runs once per session, before features load.
	 *  @return The applied pack's disableAtBoot object for the caller to merge, or nullopt when none was applied. */
	std::optional<nlohmann::json> ApplyDefaultPackIfNew();

	/** @brief Enables each newly installed Baseline pack below the active CS or E11 pack and above older Baseline packs,
	 *  along with any scene files and form edits it ships. Runs once per session, after ApplyDefaultPackIfNew has
	 *  discovered the packs.
	 *  @param bootToggles Gains the enabled packs' disableAtBoot entries. */
	void AutoEnableNewBaselines(std::optional<nlohmann::json>& bootToggles);

	/** @brief Every enabled pack's id, lowest priority first: a later pack wins any setting it shares with an earlier one. */
	const std::vector<std::string>& GetLoadOrder() const { return loadOrder; }
	/** @brief Ids of packs whose Baseline overwrites are enabled, in load order (a later pack wins). */
	const std::vector<std::string>& GetBaselinePackIds() const { return baselinePackIds; }
	/** @brief Whether a pack's Baseline overwrites are enabled. */
	bool IsBaselineEnabled(const std::string& id) const;
	/** @brief Reloads the layers a pack that is active or has its Baseline enabled supplies, so freshly exported
	 *  files take effect. The pipeline and the load order stay as they are. */
	void ReapplyIfInUse(const std::string& id);
	/** @brief Asks, once for every pack enabled since the last answer, whether Baseline packs that set settings
	 *  the user changed should replace those edits. Call every frame the menu or the CS editor is open. */
	void DrawBaselineOverlapPrompt();

	/** @brief Stops applying a pack's Baseline overwrites; its features fall back to the layers beneath,
	 *  with the user's edits kept on top.
	 *  @return False when the pack was not enabled. */
	bool RemoveBaseline(const std::string& id);

	/** @brief Moves an enabled pack one step in the load order and reapplies its layers.
	 *  @param raise True moves it later, so it wins over the pack it passes; false moves it earlier.
	 *  @return False when the pack is not enabled, is already at that end, or the new order could not be saved. */
	bool MovePack(const std::string& id, bool raise);

	/** @brief Sets the Effects 11 handoff flags from the active pack's manifest sceneControl, overlaid with the
	 *  user's choices for that pack; no active pack hands nothing off. */
	void LoadSceneControl() const;
	/** @brief Sets a feature's Effects 11 handoff flag and, with a pack active, keeps it as the user's choice for
	 *  that pack. The pack's manifest is never written. */
	void SetSceneControl(E11Handoff::Feature feature, bool handedOff);

	/** @brief SettingsUser.json section holding the active pack state, written whenever it changes. */
	static constexpr const char* kUserSettingsKey = "Presets";
	/** @brief The active pack state as stored under kUserSettingsKey; State::Save writes it with the rest. */
	nlohmann::json SerializeActiveState() const;

	/** @brief Writes a starter manifest for a pack folder that has none, so an exported Baseline shows up as a preset.
	 *  @return True when a manifest exists afterwards. */
	static bool EnsureBaselineManifest(const std::filesystem::path& packRoot, const std::string& displayName);

	/** @brief Creates the presets root if needed and opens its real path in Explorer. */
	bool OpenPresetsFolder() const;
	/** @brief Opens a pack's folder in Explorer, preferring its physical copy over the MO2 VFS path. */
	bool OpenPackFolder(const std::string& id) const;
	/** @brief Copies a pack under a new name; Discover lists it. @return The new id, or empty on failure. */
	std::string DuplicatePack(const std::string& id, const std::string& newName);

	/** @brief A pack's manifest file: `<PackId>.json`, else the legacy `preset.json` when only that exists. */
	static std::filesystem::path GetPackManifestPath(const std::filesystem::path& packRoot);

	/** @brief Parses a pack's manifest.
	 *  @param outError Receives the parse error when the manifest exists but is invalid.
	 *  @return The manifest object, or an empty object when absent or invalid. */
	static nlohmann::json ReadPackManifest(const std::filesystem::path& packRoot, std::string* outError = nullptr);

	/** @brief PackInfo::IsPipelineNeutral read from the pack's own files, for callers that can run before Discover. */
	static bool IsPipelineNeutralPack(const std::filesystem::path& packRoot);

	/** @brief Folder holding a pack's enbseries.ini + enbseries/: the manifest's `effects11.path`, then `effects11/`,
	 *  then the pack root. Empty when none validates or the manifest sets `backends.effects11` to false. */
	static std::filesystem::path ResolveEffects11Root(const std::filesystem::path& packRoot, const nlohmann::json& manifest);

private:
	UnifiedPresetCatalog() { LoadActiveState(); }

	/** @brief Reads the persisted active pack state from SettingsUser.json, clearing it when missing or bad. */
	void LoadActiveState();
	/** @brief Writes the active pack state into its SettingsUser.json section, leaving the rest of the file alone.
	 *  @return False when the user config could not be read or written. */
	bool SaveActiveState() const;

	/** @brief Drops disabled packs from the load order, puts newly enabled ones on top and sorts both id lists by it. */
	void SyncLoadOrder();
	/** @brief Enables a pack's Baseline overwrites and reapplies them to the loaded features. @return Whether that was saved. */
	bool EnableBaseline(const PackInfo& pack);
	/** @brief Removes the Baseline of every enabled pack that also ships CS or Effects 11 content, except keepId and
	 *  pipeline-neutral packs, and reverts the boot toggles those packs set to each feature's default. */
	void RemoveReplaceableBaselines(const std::string& keepId);
	/** @brief Reverts boot toggles set by removed Baseline packs to any surviving Baseline pack's choice or each
	 *  feature's default, leaving toggles the user changed since the pack set them untouched. */
	void RevertBootToggles(const std::vector<const PackInfo*>& removed) const;
	/** @brief Adds a pack whose Baseline sets settings the user changed to the pending overlap prompt. */
	void QueueBaselineOverlap(const std::string& packId, const std::vector<Feature*>& features);

	/** @brief Marks every usable CS and Effects 11 pack that is not a shipped default as seen; the caller persists.
	 *  @return The ids not seen before, in discovery order. */
	std::vector<std::string> MarkInstalledPacksSeen();
	/** @brief Adds each folder under Presets as a pack, read from its manifest. */
	void DiscoverUnifiedPacks();
	/** @brief Adds the Effects 11 install at the game root or Data folder, when present, and the library presets
	 *  no unified pack of the same name already covers. */
	void DiscoverEffects11Presets();
	/** @brief Drops enabled ids that are no longer installed or that would own a pipeline beside the active pack. */
	void PruneEnabledScenePacks();
	/** @brief Starts reading every scene pack's footprint on a worker thread; no scan may be running. */
	void StartConflictScan();
	/** @brief Cancels a running scan and waits for it to stop, which takes at most the file it is reading. */
	void StopConflictScan();
	/** @brief The scanned footprints, waiting for a running scan; empty before the first Discover. */
	const PresetActivation::PackFootprints& GetSceneFootprints() const;
	/** @brief Makes id the active pack, replacing the previous one among the enabled scene packs; the caller persists. */
	void SetPipelinePack(const std::string& id);
	/** @brief Switches to the pipeline a pack chose, recording it as the pack layer's choice; the caller persists.
	 *  @return False, recording nothing, when the pipeline cannot run. */
	bool UsePackPipeline(PostProcessingMode::Mode mode);

	/** @brief Decodes an image file into an SRV; false when missing or undecodable. */
	static bool LoadTextureSRV(const std::filesystem::path& path, winrt::com_ptr<ID3D11ShaderResourceView>& outSRV);

	std::vector<PackInfo> packs;
	std::string activePackId;
	/// Every enabled pack, lowest priority first. The two lists below say which of its layers are on, in this order.
	std::vector<std::string> loadOrder;
	/// Scene packs composed together: activePackId, which owns the pipeline, plus any pipeline-neutral packs.
	std::vector<std::string> enabledScenePackIds;
	std::shared_future<PresetActivation::PackFootprints> conflictScan;
	/// GetConflictingSettings answers for the current scan, by pack id pair.
	mutable std::map<std::pair<std::string, std::string>, std::vector<std::string>> conflictingSettings;
	/// A thread rather than std::async, whose future waits forever at process exit once Windows has killed the worker.
	std::jthread conflictScanWorker;
	std::vector<std::string> baselinePackIds;
	/// Packs seen before, so each is auto-applied or auto-enabled at most once. Empty until the first launch.
	std::vector<std::string> defaultPacksSeen;
	std::optional<PostProcessingMode::Mode> activePipeline;
	uint32_t pipelineRevision = 0;
	/// Pack id → the user's Effects 11 handoff choices for it, over the pack's own sceneControl.
	nlohmann::json sceneControlOverrides = nlohmann::json::object();

	/// Packs, and the feature names they overlap, waiting on the overlap prompt.
	std::vector<std::string> overlapPackIds;
	std::vector<std::string> overlapFeatureNames;
	Util::ConfirmationPopup overlapPrompt;
};
