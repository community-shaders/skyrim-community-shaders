#include "SceneSettingsLocationTargets.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "Utils/Format.h"

#include <algorithm>
#include <set>

using namespace SceneSettingsInternal;

namespace SceneSettingsLocationTargets
{
	using LocationTargetType = SceneSettingsManager::LocationTargetType;

	constexpr std::string_view kLocationTypePrefix = "LocType";

	bool IsValidLocationTargetType(LocationTargetType type)
	{
		return std::ranges::contains(SceneSettingsManager::kLocationTargetTypes, type);
	}

	std::string GetRegionTargetName(const RE::TESRegion* region)
	{
		auto name = Util::PrettifyIdentifier(Util::GetFormEditorID(region));
		return name.empty() ? Util::GetFormDisplayName(region->GetFormID()) : name;
	}

	bool IsLocationTypeKeyword(const RE::BGSKeyword* keyword)
	{
		return keyword && Util::GetFormEditorID(keyword).starts_with(kLocationTypePrefix);
	}

	std::string GetLocationTypeDisplayName(const RE::BGSKeyword* keyword)
	{
		assert(IsLocationTypeKeyword(keyword));
		auto name = Util::PrettifyIdentifier(Util::GetFormEditorID(keyword).substr(kLocationTypePrefix.size()));
		return name.empty() ? Util::GetFormDisplayName(keyword->GetFormID()) : name;
	}

	/** @brief A target carrying only what config matching needs; DescribeLocationTarget fills the rest. */
	static SceneSettingsManager::LocationTarget MakeTargetKey(LocationTargetType type, const RE::TESForm* form)
	{
		return { .type = type, .formKey = Util::GetFormFileKey(form), .formId = form->GetFormID() };
	}

	void DescribeLocationTarget(SceneSettingsManager::LocationTarget& target, const RE::TESForm* form,
		const std::string& cocCode)
	{
		if (!form)
			return;
		target.editorId = Util::GetFormEditorID(form);
		switch (target.type) {
		case LocationTargetType::Worldspace:
			target.name = GetLocationTargetDisplayName(form->As<RE::TESWorldSpace>());
			break;
		case LocationTargetType::LocationType:
			target.name = GetLocationTypeDisplayName(form->As<RE::BGSKeyword>());
			break;
		case LocationTargetType::Region:
			target.name = GetRegionTargetName(form->As<RE::TESRegion>());
			target.cocCode = cocCode;
			break;
		case LocationTargetType::Location:
			target.name = GetLocationTargetDisplayName(form->As<RE::BGSLocation>());
			target.cocCode = cocCode;
			break;
		case LocationTargetType::Cell:
			target.name = GetLocationTargetDisplayName(form->As<RE::TESObjectCELL>());
			target.cocCode = target.editorId;  // The coc code is the cell's own editor ID.
			break;
		default:
			break;
		}
	}

	/** @brief A target with its display fields filled. */
	static SceneSettingsManager::LocationTarget MakeDescribedTarget(LocationTargetType type, const RE::TESForm* form,
		const std::string& cocCode = {})
	{
		auto target = MakeTargetKey(type, form);
		DescribeLocationTarget(target, form, cocCode);
		return target;
	}

	SceneSettingsManager::LocationTarget MakeWorldspaceTarget(const RE::TESWorldSpace* worldspace)
	{
		return MakeDescribedTarget(LocationTargetType::Worldspace, worldspace);
	}

	SceneSettingsManager::LocationTarget MakeLocationTypeTarget(const RE::BGSKeyword* keyword)
	{
		return MakeDescribedTarget(LocationTargetType::LocationType, keyword);
	}

	SceneSettingsManager::LocationTarget MakeRegionTarget(const RE::TESRegion* region, const std::string& cocCode)
	{
		return MakeDescribedTarget(LocationTargetType::Region, region, cocCode);
	}

	SceneSettingsManager::LocationTarget MakeLocationTarget(const RE::BGSLocation* location, const std::string& cocCode)
	{
		return MakeDescribedTarget(LocationTargetType::Location, location, cocCode);
	}

	SceneSettingsManager::LocationTarget MakeCellTarget(const RE::TESObjectCELL* cell)
	{
		return MakeDescribedTarget(LocationTargetType::Cell, cell);
	}

	std::vector<SceneSettingsManager::LocationTarget> BuildLocationTargetChain(
		RE::BGSLocation* location, RE::TESObjectCELL* cell, bool describe)
	{
		// Away from the player a location still has a place in the world: the cell its marker stands in.
		if (!cell && location && location->worldLocMarker)
			if (auto marker = location->worldLocMarker.get())
				cell = marker->GetParentCell();
		const auto cocCode = describe && cell ? Util::GetFormEditorID(cell) : std::string{};

		std::vector<RE::BGSLocation*> locationChain;
		std::set<RE::FormID> visited;
		for (auto* current = location; current && visited.insert(current->GetFormID()).second; current = current->parentLoc)
			locationChain.push_back(current);
		std::reverse(locationChain.begin(), locationChain.end());

		std::vector<SceneSettingsManager::LocationTarget> targets;
		const auto addTarget = [&](LocationTargetType type, const RE::TESForm* form) {
			auto& target = targets.emplace_back(MakeTargetKey(type, form));
			if (describe)
				DescribeLocationTarget(target, form, cocCode);
		};
		if (cell && cell->IsExteriorCell())
			if (auto* worldspace = cell->GetRuntimeData().worldSpace)
				addTarget(LocationTargetType::Worldspace, worldspace);

		// Only the innermost location's types describe where the player stands.
		if (location) {
			std::vector<RE::BGSKeyword*> locationTypes;
			std::set<RE::FormID> seenLocationTypes;
			for (auto* keyword : location->GetKeywords())
				if (IsLocationTypeKeyword(keyword) && seenLocationTypes.insert(keyword->GetFormID()).second)
					locationTypes.push_back(keyword);
			std::ranges::sort(locationTypes, {}, [](const auto* keyword) {
				return NormalizeLocationFormKey(Util::GetFormFileKey(keyword));
			});
			for (auto* locationType : locationTypes)
				addTarget(LocationTargetType::LocationType, locationType);
		}

		// The sky knows which of an exterior cell's overlapping regions actually won, but only for the
		// cell the player is standing in; anywhere else the cell's own first region is the best guess.
		if (cell && cell->IsExteriorCell()) {
			RE::TESRegion* region = nullptr;
			if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
				player && player->GetParentCell() == cell && CS_ENGINE_READ(Sky, globals::game::sky))
				region = CS_ENGINE_READ(Sky, globals::game::sky)->region;
			if (!region) {
				if (auto* regions = cell->GetRegionList(false)) {
					auto regionIt = std::find_if(regions->begin(), regions->end(),
						[](auto* candidate) { return candidate != nullptr; });
					if (regionIt != regions->end())
						region = *regionIt;
				}
			}
			if (region)
				addTarget(LocationTargetType::Region, region);
		}

		for (auto* current : locationChain)
			addTarget(LocationTargetType::Location, current);
		if (cell)
			addTarget(LocationTargetType::Cell, cell);
		return targets;
	}

	std::vector<SceneSettingsManager::LocationTarget> BuildLocationCatalog()
	{
		std::vector<SceneSettingsManager::LocationTarget> targets;
		auto* dataHandler = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
		if (!dataHandler)
			return targets;

		for (auto* worldspace : dataHandler->GetFormArray<RE::TESWorldSpace>())
			if (worldspace)
				targets.push_back(MakeWorldspaceTarget(worldspace));
		for (auto* keyword : dataHandler->GetFormArray<RE::BGSKeyword>())
			if (IsLocationTypeKeyword(keyword))
				targets.push_back(MakeLocationTypeTarget(keyword));
		// A region outside any worldspace covers no cells, so it could never apply.
		for (auto* region : dataHandler->GetFormArray<RE::TESRegion>())
			if (region && region->worldSpace)
				targets.push_back(MakeRegionTarget(region, {}));
		for (auto* location : dataHandler->GetFormArray<RE::BGSLocation>())
			if (location)
				targets.push_back(MakeLocationTarget(location, {}));
		// The data handler holds cells outside the per-type form arrays, and only interiors are all resident;
		// exterior cells stream in with their worldspace. Cells with no editor ID or name cannot be told apart.
		for (auto* cell : dataHandler->interiorCells) {
			if (!cell)
				continue;
			const char* fullName = cell->GetFullName();
			if (!Util::GetFormEditorID(cell).empty() || (fullName && fullName[0] != '\0'))
				targets.push_back(MakeCellTarget(cell));
		}

		std::erase_if(targets, [](const auto& target) { return target.formKey.empty(); });
		std::ranges::sort(targets, [](const auto& lhs, const auto& rhs) {
			return std::tie(lhs.type, lhs.name, lhs.formKey) < std::tie(rhs.type, rhs.name, rhs.formKey);
		});
		return targets;
	}

	RE::TESForm* ResolveLocationTargetForm(std::string_view formKey)
	{
		const auto parsed = Util::ParseSpid(std::string(formKey));
		if (parsed.localFormId == 0)
			return nullptr;
		const auto formId = parsed.pluginName.empty() ? parsed.localFormId : Util::SpidToFormId(std::string(formKey));
		return formId != 0 ? RE::TESForm::LookupByID(formId) : nullptr;
	}

	std::vector<SceneSettingsManager::LocationTarget> ResolveLocationTargetChain(
		LocationTargetType type, std::string_view formKey)
	{
		// A location type is shared by places everywhere, so the player's chain says nothing about it.
		if (auto* manager = SceneSettingsManager::GetSingleton(); manager && type != LocationTargetType::LocationType) {
			const auto& currentTargets = manager->GetCurrentLocationTargets();
			const auto normalizedKey = NormalizeLocationFormKey(formKey);
			if (std::any_of(currentTargets.begin(), currentTargets.end(), [&](const auto& target) {
					return target.type == type && NormalizeLocationFormKey(target.formKey) == normalizedKey;
				}))
				return currentTargets;
		}
		auto* form = ResolveLocationTargetForm(formKey);
		if (!form)
			return {};
		switch (type) {
		case LocationTargetType::Worldspace:
			if (auto* worldspace = form->As<RE::TESWorldSpace>())
				return { MakeWorldspaceTarget(worldspace) };
			return {};
		case LocationTargetType::LocationType:
			if (auto* keyword = form->As<RE::BGSKeyword>(); IsLocationTypeKeyword(keyword))
				return { MakeLocationTypeTarget(keyword) };
			return {};
		case LocationTargetType::Region:
			// A region is reached through the cells it covers, so away from them only its worldspace bounds it.
			if (auto* region = form->As<RE::TESRegion>()) {
				std::vector<SceneSettingsManager::LocationTarget> targets;
				if (region->worldSpace)
					targets.push_back(MakeWorldspaceTarget(region->worldSpace));
				targets.push_back(MakeRegionTarget(region, {}));
				return targets;
			}
			return {};
		case LocationTargetType::Location:
			return BuildLocationTargetChain(form->As<RE::BGSLocation>(), nullptr);
		case LocationTargetType::Cell:
			if (auto* cell = form->As<RE::TESObjectCELL>())
				return BuildLocationTargetChain(cell->GetLocation(), cell);
			return {};
		default:
			return {};
		}
	}

	std::optional<SceneSettingsManager::LocationTarget> ResolveLocationTarget(
		LocationTargetType type, std::string_view formKey)
	{
		const auto chain = ResolveLocationTargetChain(type, formKey);
		const auto normalizedKey = NormalizeLocationFormKey(formKey);
		const auto target = std::ranges::find_if(chain, [&](const auto& link) {
			return link.type == type && NormalizeLocationFormKey(link.formKey) == normalizedKey;
		});
		return target != chain.end() ? std::optional(*target) : std::nullopt;
	}

	std::optional<bool> GetLocationChainInteriorState(
		const std::vector<SceneSettingsManager::LocationTarget>& targets)
	{
		for (const auto& target : targets) {
			// Worldspaces and regions only ever hold exterior cells.
			if (target.type == LocationTargetType::Worldspace || target.type == LocationTargetType::Region)
				return false;
			if (target.type == LocationTargetType::Cell)
				if (auto* form = ResolveLocationTargetForm(target.formKey))
					if (auto* cell = form->As<RE::TESObjectCELL>())
						return cell->IsInteriorCell();
		}
		return std::nullopt;
	}
}
