#include "SceneSettingsManager.h"
#include "Snapshot/EngineReads.h"

#include "I18n/I18n.h"
#include "SceneSettingsContextRules.h"
#include "SceneSettingsInternal.h"
#include "SceneSettingsLocationTargets.h"
#include "Utils/Game.h"

#include <algorithm>
#include <cmath>
#include <set>

using namespace SceneSettingsInternal;
using namespace SceneSettingsLocationTargets;
using namespace SceneSettingsContextRules;

const SceneSettingsManager::LocationSceneConfig SceneSettingsManager::kEmptyLocationConfig{};

std::string SceneSettingsManager::GetLocationConfigKey(LocationTargetType type, std::string_view formKey)
{
	// The UI asks per control per frame; normalizing parses the form key and depends on nothing else.
	thread_local std::map<std::string, std::string, std::less<>> normalizedFormKeys;
	auto normalized = normalizedFormKeys.find(formKey);
	if (normalized == normalizedFormKeys.end())
		normalized = normalizedFormKeys.emplace(formKey, NormalizeLocationFormKey(formKey)).first;
	return std::format("{}:{}", GetLocationTargetTypeName(type), normalized->second);
}

const char* SceneSettingsManager::GetLocationSectionName(LocationTargetType type)
{
	switch (type) {
	case LocationTargetType::Worldspace:
		return "worldspaces";
	case LocationTargetType::LocationType:
		return "locationTypes";
	case LocationTargetType::Region:
		return "regions";
	case LocationTargetType::Location:
		return "locations";
	case LocationTargetType::Cell:
		return "cells";
	default:
		return "invalid";
	}
}

const char* SceneSettingsManager::GetLocationTargetTypeDisplayName(LocationTargetType type)
{
	switch (type) {
	case LocationTargetType::Worldspace:
		return T("cs_editor.location_type.worldspace", "Worldspace");
	case LocationTargetType::LocationType:
		return T("cs_editor.location_type.location_type", "Location Type");
	case LocationTargetType::Region:
		return T("cs_editor.location_type.region", "Region");
	case LocationTargetType::Location:
		return T("cs_editor.location_type.location", "Location");
	case LocationTargetType::Cell:
		return T("cs_editor.location_type.cell", "Cell");
	default:
		return T("cs_editor.location_type.invalid", "Invalid");
	}
}

const char* SceneSettingsManager::GetLocationTargetTypeName(LocationTargetType type)
{
	switch (type) {
	case LocationTargetType::Worldspace:
		return "Worldspace";
	case LocationTargetType::LocationType:
		return "LocationType";
	case LocationTargetType::Region:
		return "Region";
	case LocationTargetType::Location:
		return "Location";
	case LocationTargetType::Cell:
		return "Cell";
	default:
		return "Invalid";
	}
}

const std::vector<SceneSettingsManager::LocationTarget>& SceneSettingsManager::GetCurrentLocationTargets() const
{
	GetCurrentLocationTargetKeys();
	if (!locationTargetsDescribed) {
		const auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(cachedTargetCellId);
		const auto cocCode = cell ? Util::GetFormEditorID(cell) : std::string{};
		for (auto& target : cachedLocationTargets)
			DescribeLocationTarget(target, RE::TESForm::LookupByID(target.formId), cocCode);
		locationTargetsDescribed = true;
	}
	return cachedLocationTargets;
}

void SceneSettingsManager::CaptureLocation(ContextBlock& a_block)
{
	auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	auto* cell = player ? player->GetParentCell() : nullptr;
	if (!player || !cell)
		return;
	a_block.hasPlayerCell = true;
	a_block.interior = Util::IsInterior();
	auto* location = player->GetCurrentLocation();
	if (!location)
		location = cell->GetLocation();
	const auto* worldspace = player->GetWorldspace();
	a_block.locationId = location ? location->GetFormID() : 0;
	a_block.cellId = cell->GetFormID();
	a_block.worldspaceId = worldspace ? worldspace->GetFormID() : 0;
	a_block.regionId = GetActiveRegionId(cell);
	a_block.locationTargets = BuildLocationTargetChain(location, cell, false);
}

const std::vector<SceneSettingsManager::LocationTarget>& SceneSettingsManager::GetCurrentLocationTargetKeys() const
{
	if (UsesCapturedContext()) {
		// The graph modes take the chain the capture built on the game thread.
		const auto* context = CapturedContext();
		if (!context || !context->hasPlayerCell) {
			cachedTargetLocationId = 0;
			cachedTargetCellId = 0;
			cachedTargetRegionId = 0;
			locationTargetsCached = false;
			cachedLocationTargets.clear();
			return cachedLocationTargets;
		}
		if (locationTargetsCached && cachedTargetLocationId == context->locationId && cachedTargetCellId == context->cellId &&
			cachedTargetRegionId == context->regionId)
			return cachedLocationTargets;
		cachedLocationTargets = context->locationTargets;
		locationTargetsDescribed = false;
		cachedTargetRegionId = context->regionId;
		cachedTargetLocationId = context->locationId;
		cachedTargetCellId = context->cellId;
		locationTargetsCached = true;
		return cachedLocationTargets;
	}
	auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
	auto* cell = player ? player->GetParentCell() : nullptr;
	if (!player || !cell) {
		cachedTargetLocationId = 0;
		cachedTargetCellId = 0;
		cachedTargetRegionId = 0;
		locationTargetsCached = false;
		cachedLocationTargets.clear();
		return cachedLocationTargets;
	}

	auto* location = player->GetCurrentLocation();
	if (!location)
		location = cell->GetLocation();
	const auto locationId = location ? location->GetFormID() : 0;
	const auto cellId = cell->GetFormID();
	// Regions overlap within a cell, so the winning one can change without the cell changing.
	const auto regionId = GetActiveRegionId(cell);
	if (locationTargetsCached && cachedTargetLocationId == locationId &&
		cachedTargetCellId == cellId && cachedTargetRegionId == regionId)
		return cachedLocationTargets;

	cachedLocationTargets = BuildLocationTargetChain(location, cell, false);
	locationTargetsDescribed = false;
	cachedTargetRegionId = regionId;
	cachedTargetLocationId = locationId;
	cachedTargetCellId = cellId;
	locationTargetsCached = true;
	return cachedLocationTargets;
}

std::vector<SceneSettingsManager::LocationTarget> SceneSettingsManager::GetAuthoredLocationTargets() const
{
	return CollectLocationTargets(true);
}

std::vector<SceneSettingsManager::LocationTarget> SceneSettingsManager::GetPresetLocationTargets() const
{
	return CollectLocationTargets(false);
}

size_t SceneSettingsManager::GetPresetLocationCount() const
{
	return static_cast<size_t>(std::ranges::count_if(locationSceneConfigs, [](const auto& item) { return !item.second.userAuthored; }));
}

bool SceneSettingsManager::IsLocationTargetListed(LocationTargetType type, std::string_view formKey) const
{
	return FindLocationConfig(type, formKey) != nullptr;
}

std::vector<SceneSettingsManager::LocationTarget> SceneSettingsManager::CollectLocationTargets(bool authored) const
{
	std::vector<LocationTarget> targets;
	for (const auto& [configKey, config] : locationSceneConfigs) {
		if (config.userAuthored != authored)
			continue;
		// formId is left unresolved: an authored target may name content that is not loaded, and
		// SpidToFormId warns on every miss. Callers that need the live form resolve it themselves.
		targets.push_back({
			.type = config.type,
			.formKey = config.formKey,
			.name = config.name.empty() ? configKey : config.name,
			.editorId = config.editorId,
			.cocCode = config.cocCode,
		});
	}
	std::ranges::sort(targets, [](const auto& lhs, const auto& rhs) { return lhs.name < rhs.name; });
	return targets;
}

const std::vector<SceneSettingsManager::LocationTarget>& SceneSettingsManager::GetLocationCatalog() const
{
	if (!cachedLocationCatalog)
		cachedLocationCatalog = BuildLocationCatalog();
	return *cachedLocationCatalog;
}

bool SceneSettingsManager::AddLocationTarget(const LocationTarget& target)
{
	if (!TryEnsureLocationDataLoaded() || target.formKey.empty() ||
		IsLocationTargetAuthored(target.type, target.formKey))
		return false;

	EnsureAuthoredLocationConfig(target.type, target.formKey, target.name, target.cocCode, target.editorId);
	PrepareLocationUserSettingsMutation(target.type, target.formKey, false);
	SaveAllUserSettings();
	return true;
}

bool SceneSettingsManager::IsLocationTargetAuthored(LocationTargetType type, std::string_view formKey) const
{
	return GetLocationConfig(type, formKey).userAuthored;
}

void SceneSettingsManager::RemoveLocationTarget(LocationTargetType type, const std::string& formKey)
{
	if (!TryEnsureLocationDataLoaded())
		return;

	auto it = locationSceneConfigs.find(GetLocationConfigKey(type, formKey));
	if (it == locationSceneConfigs.end())
		return;

	const auto removedEntries = EraseUserEntries(it->second.entries);
	// Shipped overwrites keep the config alive; without them nothing is left to remember.
	if (it->second.entries.empty())
		locationSceneConfigs.erase(it);
	else
		it->second.userAuthored = false;

	// The loader treats presence in the user document as ownership, so the target has to leave it
	// entirely. Deleting only its entries would resurrect the target on the next launch.
	PrepareLocationUserSettingsMutation(type, formKey, false);
	for (const auto* sectionName : { GetLocationSectionName(type),
			 type == LocationTargetType::LocationType ? kLegacyLocationTypeSectionName : nullptr }) {
		if (!sectionName)
			continue;
		if (auto sectionIt = unresolvedLocationUserSettings.find(sectionName);
			sectionIt != unresolvedLocationUserSettings.end())
			for (const auto& rawFormKey : MatchingRawLocationKeys(*sectionIt, type, formKey))
				sectionIt->erase(rawFormKey);
	}

	if (removedEntries != 0)
		BumpEntryPresentationRevision();
	CommitSceneSettingChanges();
}

SceneSettingsManager::LocationSceneConfig& SceneSettingsManager::GetLocationConfigMut(
	LocationTargetType type, const std::string& formKey, const std::string& name)
{
	const auto canonicalFormKey = CanonicalizeResolvedLocationFormKey(formKey);
	auto& config = locationSceneConfigs[GetLocationConfigKey(type, canonicalFormKey)];
	config.type = type;
	config.formKey = canonicalFormKey;
	if (!name.empty())
		config.name = name;
	return config;
}

SceneSettingsManager::LocationSceneConfig& SceneSettingsManager::EnsureAuthoredLocationConfig(
	LocationTargetType type, const std::string& formKey, const std::string& name, const std::string& cocCode,
	const std::string& editorId)
{
	auto& config = GetLocationConfigMut(type, formKey, name);
	if (!cocCode.empty())
		config.cocCode = cocCode;
	if (!editorId.empty())
		config.editorId = editorId;
	config.userAuthored = true;
	return config;
}

SceneSettingsManager::LocationSceneConfig& SceneSettingsManager::EnsureAuthoredLocationConfig(
	LocationTargetType type, const std::string& formKey)
{
	if (auto* config = FindLocationConfig(type, formKey); config && config->userAuthored)
		return *config;

	// A preset-only config is dropped when its pack is disabled, leaving the live form as the only identity.
	const auto& existing = GetLocationConfig(type, formKey);
	LocationTarget identity{ .name = existing.name, .editorId = existing.editorId, .cocCode = existing.cocCode };
	if (identity.name.empty() || identity.editorId.empty() || identity.cocCode.empty()) {
		if (const auto live = ResolveLocationTarget(type, formKey)) {
			const auto fill = [](std::string& field, const std::string& liveValue) {
				if (field.empty())
					field = liveValue;
			};
			fill(identity.name, live->name);
			fill(identity.editorId, live->editorId);
			fill(identity.cocCode, live->cocCode);
		}
	}
	return EnsureAuthoredLocationConfig(type, formKey, identity.name, identity.cocCode, identity.editorId);
}

const SceneSettingsManager::LocationSceneConfig& SceneSettingsManager::GetLocationConfig(
	LocationTargetType type, std::string_view formKey) const
{
	const auto* config = FindLocationConfig(type, formKey);
	return config ? *config : kEmptyLocationConfig;
}

const SceneSettingsManager::LocationSceneConfig* SceneSettingsManager::FindLocationConfig(
	LocationTargetType type, std::string_view formKey) const
{
	auto it = locationSceneConfigs.find(GetLocationConfigKey(type, formKey));
	return it != locationSceneConfigs.end() ? &it->second : nullptr;
}

SceneSettingsManager::LocationSceneConfig* SceneSettingsManager::FindLocationConfig(
	LocationTargetType type, std::string_view formKey)
{
	return const_cast<LocationSceneConfig*>(std::as_const(*this).FindLocationConfig(type, formKey));
}

std::optional<json> SceneSettingsManager::ResolveLocationLowerValue(LocationTargetType type,
	std::string_view formKey, const SettingAddress& address, EntrySource selectedSource)
{
	auto baseline = GetBaselineValue(address);
	if (!IsSceneSettingPrimitive(baseline))
		return std::nullopt;
	auto lowerLayers = BuildLocationLowerLayers(type, formKey, selectedSource);
	if (!lowerLayers)
		return std::nullopt;
	if (auto valueIt = lowerLayers->find(address); valueIt != lowerLayers->end() &&
												   IsSceneSettingPrimitive(valueIt->second))
		return valueIt->second;
	return baseline;
}

std::optional<SceneSettingsManager::ResolvedSettingMap> SceneSettingsManager::BuildLocationLowerLayers(
	LocationTargetType type, std::string_view formKey, std::optional<EntrySource> selectedSource)
{
	ResolvedSettingMap lowerLayers;
	const auto locationTargets = ResolveLocationTargetChain(type, formKey);
	// The target being edited is not necessarily where the player stands, so its own chain decides
	// which layers sit underneath it. An unresolved chain falls back to the general TOD/weather one.
	const bool interior = GetLocationChainInteriorState(locationTargets).value_or(false);
	// The resolvers read the shared snapshot, which the live resolve must get back untouched.
	const SKSE::stl::scope_exit restoreSnapshot([this, liveSnapshot = blendSnapshot]() noexcept { blendSnapshot = liveSnapshot; });
	RefreshBlendSnapshot(interior);
	if (interior) {
		ResolveInteriorSettings(lowerLayers);
	} else {
		const auto& timeOfDayValues = BuildTimeOfDayValueGroups();
		ResolveTimeOfDaySettings(lowerLayers, timeOfDayValues);
		ResolveWeatherSettings(lowerLayers, timeOfDayValues);
	}

	bool targetFound = false;
	PeriodSettingMap periodValues;
	const auto selectedTargetKey = GetLocationConfigKey(type, formKey);
	for (const auto& target : locationTargets) {
		const auto targetKey = GetLocationConfigKey(target.type, target.formKey);
		auto configIt = locationSceneConfigs.find(targetKey);
		if (targetKey == selectedTargetKey) {
			targetFound = true;
			// A user entry sits above the overwrite it shadows, so the overwrite is its lower layer.
			// A capture deliberately passes the overwrite layer here to resolve beneath it instead.
			if (selectedSource == EntrySource::User && configIt != locationSceneConfigs.end()) {
				std::vector<SettingEntry> overwrites;
				std::ranges::copy_if(configIt->second.entries, std::back_inserter(overwrites),
					[](const SettingEntry& entry) { return entry.source == EntrySource::Overwrite; });
				ResolveLocationLink(overwrites, configIt->second.timeOfDayEnabled, lowerLayers, periodValues, nullptr);
			}
			break;
		}
		if (configIt != locationSceneConfigs.end())
			ResolveLocationLink(
				configIt->second.entries, configIt->second.timeOfDayEnabled, lowerLayers, periodValues, nullptr);
	}
	if (!targetFound)
		return std::nullopt;
	BlendLocationPeriodValues(lowerLayers, periodValues);
	return lowerLayers;
}

void SceneSettingsManager::PrepareLocationUserSettingsMutation(LocationTargetType type,
	std::string_view formKey, bool replaceMalformedEntries)
{
	locationUserSettingsModified = true;
	if (!unresolvedLocationUserSettings.is_object())
		unresolvedLocationUserSettings = json::object();
	const auto canonicalFormKey = CanonicalizeResolvedLocationFormKey(formKey);
	const auto targetKey = GetLocationConfigKey(type, canonicalFormKey);
	// Pinning the mode keeps a later preset from flipping which set the user's edits land in.
	if (auto* config = FindLocationConfig(type, canonicalFormKey))
		config->userTimeOfDayEnabled = config->timeOfDayEnabled;
	PrepareRawUserTarget(
		unresolvedLocationUserSettings[GetLocationSectionName(type)], canonicalFormKey,
		[&](const std::string& rawFormKey) {
			return GetLocationConfigKey(type, CanonicalizeResolvedLocationFormKey(rawFormKey)) == targetKey;
		},
		replaceMalformedEntries,
		[](json& alias) {
			for (const char* key : { "type", "name", "editorId", "coc" })
				alias.erase(key);
		});
}

void SceneSettingsManager::RemoveLocationSetting(LocationTargetType type, const std::string& formKey, size_t index)
{
	if (auto* config = FindLocationConfig(type, formKey))
		RemovePeriodicEntry(*config, index, [this, type, &formKey] { PrepareLocationUserSettingsMutation(type, formKey, false); });
}

std::vector<std::string> SceneSettingsManager::MatchingRawLocationKeys(const json& section,
	LocationTargetType type, std::string_view formKey)
{
	std::vector<std::string> keys;
	if (!section.is_object())
		return keys;
	const auto targetKey = GetLocationConfigKey(type, formKey);
	for (const auto& [rawFormKey, rawConfig] : section.items())
		if (rawConfig.is_object() &&
			GetLocationConfigKey(type, CanonicalizeResolvedLocationFormKey(rawFormKey)) == targetKey)
			keys.push_back(rawFormKey);
	return keys;
}

std::optional<float> SceneSettingsManager::GetLocationEntryTransitionSeconds(
	LocationTargetType type, std::string_view formKey, size_t index) const
{
	const auto& config = GetLocationConfig(type, formKey);
	return index < config.entries.size() ? config.entries[index].transitionSeconds : std::nullopt;
}

void SceneSettingsManager::SetLocationEntryTransitionSeconds(LocationTargetType type,
	const std::string& formKey, std::span<const size_t> indices, std::optional<float> seconds,
	bool deferSave)
{
	auto* config = FindLocationConfig(type, formKey);
	if (!config || indices.empty())
		return;
	if (seconds) {
		if (!std::isfinite(*seconds))
			return;
		seconds = std::clamp(*seconds, 0.0f, kMaxLocationTransitionSeconds);
	}

	// A component of an aggregate control cannot transition on its own, so the edit takes its siblings.
	auto& locationEntries = config->entries;
	std::set<size_t> expandedIndices;
	for (const auto index : indices) {
		if (index >= locationEntries.size())
			return;
		expandedIndices.insert(index);
		const auto& selectedEntry = locationEntries[index];
		const auto selectedGroup = GetCopyGroupKey({ selectedEntry.featureShortName,
			selectedEntry.settingPath, selectedEntry.settingKey });
		if (std::get<5>(selectedGroup) == SettingControlType::Scalar)
			continue;
		for (size_t candidateIndex = 0; candidateIndex < locationEntries.size(); ++candidateIndex) {
			const auto& candidate = locationEntries[candidateIndex];
			if (candidate.source == selectedEntry.source &&
				GetCopyGroupKey({ candidate.featureShortName, candidate.settingPath,
					candidate.settingKey }) == selectedGroup)
				expandedIndices.insert(candidateIndex);
		}
	}

	// Reject the whole edit up front: a transition only means something on a transitionable user float.
	for (const auto index : expandedIndices) {
		const auto& entry = locationEntries[index];
		if (entry.source != EntrySource::User || !IsNumericValue(entry.value) ||
			!FindAllowedCatalogSetting(entry.featureShortName, entry.settingPath, entry.settingKey, true))
			return;
	}

	bool changed = false;
	for (const auto index : expandedIndices) {
		auto& entry = locationEntries[index];
		if (entry.transitionSeconds == seconds)
			continue;
		entry.transitionSeconds = seconds;
		entry.retainSerializedTransition = false;
		changed = true;
	}
	if (!changed)
		return;

	PrepareLocationUserSettingsMutation(type, formKey, false);
	ReapplyAndSaveOrDefer(deferSave);
}

bool SceneSettingsManager::HasLocationEntry(LocationTargetType type, std::string_view formKey,
	const std::string& featureShortName, const std::vector<std::string>& settingPath,
	const std::string& settingKey, TimeOfDayPeriod period, std::optional<EntrySource> source) const
{
	return HasEntryForPeriod(GetLocationConfig(type, formKey).entries, featureShortName, settingPath, settingKey, period, source);
}
