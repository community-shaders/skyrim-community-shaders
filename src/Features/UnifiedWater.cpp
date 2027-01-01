#include "UnifiedWater.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/UnifiedWater/WorldFlowMap.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/FormReload.h"
#include "Utils/Hash.h"
#include "Utils/MenuState.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Util.h"
#include "Utils/VersionedRelocation.h"

#define I18N_KEY_PREFIX "feature.unified_water."

#include "RE/B/BSAtomic.h"
#include "RE/P/PlayerCharacter.h"
#include "Utils/DebugSection.h"

#include <imgui_internal.h>

namespace
{
	bool IsInteriorCellActive()
	{
		const auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
		if (tes && tes->interiorCell)
			return true;

		// TES::interiorCell can lag behind during load transitions
		const auto player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
		const auto cell = player ? player->GetParentCell() : nullptr;
		return cell && cell->IsInteriorCell();
	}

	/** @brief Logs the resource error alongside whether the process can see the loose file; the path stays relative so USVFS-virtualised files resolve. */
	void LogMeshLoadFailure(RE::BSResource::ErrorCode error, const char* dataRelativePath)
	{
		std::error_code ec;
		logger::error("[Unified Water] {} load failed: {}, loose file present: {}", dataRelativePath, magic_enum::enum_name(error),
			std::filesystem::exists(std::filesystem::path("Data") / dataRelativePath, ec));
	}

	bool IsShortBranch(const std::uint8_t opcode)
	{
		return opcode == 0xEB || (opcode >= 0x70 && opcode <= 0x7F);
	}

	bool IsNearConditionalBranch(const std::uint8_t first, const std::uint8_t second)
	{
		return first == 0x0F && second >= 0x80 && second <= 0x8F;
	}

	void PatchBranchToUnconditional(const std::uintptr_t address, const char* label)
	{
		const auto bytes = reinterpret_cast<const std::uint8_t*>(address);

		// Match the branch width in the loaded executable before patching
		if (IsShortBranch(bytes[0])) {
			REL::safe_write(address, &REL::JMP8, 1);
			logger::debug("[Unified Water] Patched short branch for {} at {:X}", label, address);
			return;
		}

		if (IsNearConditionalBranch(bytes[0], bytes[1])) {
			// Preserve the existing rel32 target when replacing a near conditional jump
			constexpr std::uint8_t patch[2] = { REL::NOP, REL::JMP32 };
			REL::safe_write(address, patch, sizeof(patch));
			logger::debug("[Unified Water] Patched near branch for {} at {:X}", label, address);
			return;
		}

		logger::error("[Unified Water] Skipping {} patch at {:X}: unexpected branch bytes {:02X} {:02X}", label, address, bytes[0], bytes[1]);
	}

	bool CanPatchBranch(const std::uintptr_t address)
	{
		const auto bytes = reinterpret_cast<const std::uint8_t*>(address);
		return IsShortBranch(bytes[0]) || IsNearConditionalBranch(bytes[0], bytes[1]);
	}

	/** @brief Disables the vanilla LOD water path that Unified Water supersedes. Irreversible, so it must only run once water resources are validated. */
	bool DisableVanillaWaterLOD()
	{
		// DataLoaded can run more than once, and re-patching a patched branch no longer matches either encoding
		static bool patched = false;
		if (patched)
			return true;

		// Skip iterating attached meshes and calling TESWaterSystem::AddLODWater, this is handled in Attach now
		const auto attachedMeshAddLoop = REL::RelocationID(30934, 31737).address() + REL::Relocate(0x109, 0x109);
		const auto lodWaterAddLoop = REL::RelocationID(30978, 31751).address() + REL::Relocate(0x54, 0xEA);

		if (!CanPatchBranch(attachedMeshAddLoop) || !CanPatchBranch(lodWaterAddLoop)) {
			logger::error("[Unified Water] Unexpected branch bytes at {:X} or {:X}; another mod may patch the same code", attachedMeshAddLoop, lodWaterAddLoop);
			return false;
		}
		patched = true;

		PatchBranchToUnconditional(attachedMeshAddLoop, "attached mesh add loop");
		PatchBranchToUnconditional(lodWaterAddLoop, "LOD water add loop");

		return true;
	}

	/** @brief Hands @p object to the engine's deferred release queue, which destroys it at a safe point once the caller's references drop. */
	void QueueDeferredRelease(RE::NiPointer<RE::NiRefObject>& object)
	{
		static REL::Relocation<void(RE::NiPointer<RE::NiRefObject>*)> func{ REL::RelocationID(69180, 70544) };
		func(&object);
	}

	/** @brief Erases the entry at @p it, queueing it for deferred release as the engine's own array erase does. */
	template <class Entry>
	void EraseEntry(RE::BSTArray<RE::NiPointer<Entry>>& entries, typename RE::BSTArray<RE::NiPointer<Entry>>::iterator it)
	{
		RE::NiPointer<RE::NiRefObject> released{ it->get() };
		QueueDeferredRelease(released);
		entries.erase(it);
	}

	/**
	 * @brief Removes @p entry from @p entries when the array holds its last reference, as TESWaterSystem::RemoveWater does.
	 * @param firstNew Size of @p entries before the tile's AddWater; entries from this index on were created by it and are always removed.
	 */
	template <class Entry>
	void RemoveOrphanedEntry(RE::BSTArray<RE::NiPointer<Entry>>& entries, const Entry* entry, std::uint32_t firstNew)
	{
		if (!entry)
			return;
		const auto it = std::ranges::find_if(entries, [&](const auto& candidate) { return candidate.get() == entry; });
		if (it == entries.end())
			return;
		// A tile-created entry points at the tile's material, so a transient reference from another thread must not keep it listed past the tile
		if (static_cast<std::uint32_t>(it - entries.begin()) < firstNew && entry->GetRefCount() != 1)
			return;
		EraseEntry(entries, it);
	}

	/** @brief The BSWaterShaderProperty on @p geometry, or nullptr when it has another shader property. */
	RE::BSWaterShaderProperty* GetWaterShaderProperty(const RE::BSGeometry* geometry)
	{
		const auto prop = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
		return prop && prop->GetRTTI() == globals::rtti::BSWaterShaderPropertyRTTI.get() ? static_cast<RE::BSWaterShaderProperty*>(prop) : nullptr;
	}

	/** @brief The water material of @p object's shape, or nullptr. */
	RE::BSWaterShaderMaterial* GetWaterMaterial(const RE::TESWaterObject* object)
	{
		const auto prop = object ? GetWaterShaderProperty(object->shape.get()) : nullptr;
		return prop ? static_cast<RE::BSWaterShaderMaterial*>(prop->GetBaseMaterial()) : nullptr;
	}

	/**
	 * @brief Makes every entry's waterMaterial a material a water in waterObjects still owns, or evicts the entry when none does.
	 * Entries keep a raw pointer to the creating water's material, and RemoveWater and the per-frame prune release that water without updating it.
	 * The caller must hold TESWaterSystem::lock; the stored pointer is only compared, never dereferenced.
	 */
	template <class Entry>
	void RepairSharedMaterials(const RE::TESWaterSystem* waterSystem, RE::BSTArray<RE::NiPointer<Entry>>& entries, RE::NiPointer<Entry> RE::TESWaterObject::* member)
	{
		for (auto index = entries.size(); index-- > 0;) {
			const auto entry = entries[index].get();
			if (!entry)
				continue;
			RE::BSWaterShaderMaterial* replacement = nullptr;
			bool current = false;
			for (const auto& object : waterSystem->waterObjects) {
				if (!object || (object.get()->*member).get() != entry)
					continue;
				const auto material = GetWaterMaterial(object.get());
				if (!material)
					continue;
				if (material == entry->waterMaterial) {
					current = true;
					break;
				}
				if (!replacement)
					replacement = material;
			}
			if (current)
				continue;
			// A null waterMaterial faults in AddWater, so an entry with no live material is dropped
			if (replacement)
				entry->waterMaterial = replacement;
			else
				EraseEntry(entries, entries.begin() + index);
		}
	}
}

void UnifiedWater::TESWaterSystem_AddWater::thunk(RE::TESWaterSystem* waterSystem, RE::NiAVObject* water, RE::TESWaterForm* waterType, float waterHeight, const RE::BSTArray<RE::NiPointer<RE::BSMultiBoundAABB>>* multiBounds, bool noDisplacement, bool isProcedural)
{
	RE::BSSpinLockGuard guard(waterSystem->lock);
	RepairSharedMaterials(waterSystem, waterSystem->waterReflections, &RE::TESWaterObject::reflections);
	RepairSharedMaterials(waterSystem, waterSystem->waterNormals, &RE::TESWaterObject::normals);
	func(waterSystem, water, waterType, waterHeight, multiBounds, noDisplacement, isProcedural);
}

void UnifiedWater::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	const auto tooltip = [] {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("regenerate_tooltip"), "Takes effect the next time the game starts."));
	};
	if (Util::Button(T(TKEY("regenerate_flowmap"), "Regenerate Flowmap")))
		WaterFlowMap::RemoveFile();
	tooltip();

	if (Util::Button(T(TKEY("regenerate_caches"), "Regenerate Caches")) && IsWaterDataReady()) {
		// The loading screen draws this menu too while the game replaces its forms and the caches are loaded again.
		if (const Util::FormReload::Reading reading; reading)
			WaterCache::RemoveFiles();
	}
	tooltip();
}

void UnifiedWater::DrawOverlay()
{
	const auto& progress = waterCache.GetProgress();
	const uint32_t total = progress.total;
	const uint32_t failed = progress.failed;
	if (!total && !failed)
		return;

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;
	const auto& style = ImGui::GetStyle();

	// Stack below shader compilation window if it's visible this frame
	float vOffset = 0.0f;
	if (auto* shaderWin = ImGui::FindWindowByName("ShaderCompilationInfo")) {
		if (shaderWin->Active) {
			vOffset = (shaderWin->Pos.y + shaderWin->Size.y) - pos + style.ItemSpacing.y;
		}
	}

	auto& themeSettings = Menu::GetSingleton()->GetTheme();

	if (total) {
		const uint32_t done = progress.done;
		auto progressTitle = T(TKEY("generating_water_cache"), "Generating Water Cache:");
		auto percent = static_cast<float>(done) / static_cast<float>(total);
		auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", done, total, 100 * percent);

		ImGui::SetNextWindowPos(ImVec2(pos, pos + vOffset));
		if (!ImGui::Begin("UWCacheCreationInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
			ImGui::End();
			return;
		}
		ImGui::TextUnformatted(progressTitle);
		ImGui::ProgressBar(percent, ImVec2(0.0f, 0.0f), progressOverlay.c_str());

		ImGui::End();
	} else {
		ImGui::SetNextWindowPos(ImVec2(pos, pos + vOffset));
		if (!ImGui::Begin("UWCacheCreationInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
			ImGui::End();
			return;
		}

		ImGui::TextColored(themeSettings.StatusPalette.Error, T("feature.unified_water.error_water_cache_generation_failed_for_worldspaces_check", "ERROR: Water cache generation failed for %d WorldSpaces. Check installation and CommunityShaders.log"), failed);

		ImGui::End();
	}
}

bool UnifiedWater::IsOverlayVisible() const
{
	return true;
}

void UnifiedWater::DataLoaded()
{
	if (IsWaterDataReady())
		return;

	auto args = RE::BSModelDB::DBTraits::ArgsType();
	args.unk8 = false;
	args.unkA = false;
	args.postProcess = false;
	RE::NiPointer<RE::NiNode> nif;

	const auto fail = [this](std::string reason) {
		logger::error("[Unified Water] {}; distant water falls back to vanilla LOD", reason);
		failedLoadedMessage = std::move(reason);
	};

	if (const auto error = RE::BSModelDB::Demand("meshes\\water\\watermesh.nif", nif, args); error != RE::BSResource::ErrorCode::kNone) {
		LogMeshLoadFailure(error, "meshes\\water\\WaterMesh.nif");
		fail("Failed to load water mesh");
		return;
	}
	if (!nif || nif->GetChildren().empty() || !nif->GetChildren().front() || !nif->GetChildren().front()->AsNode() || nif->GetChildren().front()->AsNode()->GetChildren().empty()) {
		fail("Invalid water mesh hierarchy");
		return;
	}
	const auto waterChild = nif->GetChildren().front()->AsNode()->GetChildren().front();
	const auto waterShape = waterChild ? waterChild->AsTriShape() : nullptr;
	if (!waterShape) {
		fail("Water mesh does not contain valid TriShape");
		return;
	}
	auto loadedWaterMesh = RE::NiPointer(waterShape);
	logger::debug("[Unified Water] Water mesh loaded");
	const bool cachesLoaded = waterCache.Load(CacheIdentity());
	waterCache.ShrinkPluginCopies();
	if (!cachesLoaded) {
		fail("Water cache initialization failed");
		return;
	}
	if (!DisableVanillaWaterLOD()) {
		fail("Could not disable vanilla water LOD");
		return;
	}
	waterMesh = std::move(loadedWaterMesh);
	failedLoadedMessage.clear();
	waterDataReady.store(true, std::memory_order_release);
}

void UnifiedWater::FormsUnloading()
{
	if (IsWaterDataReady())
		waterCache.DropForms();
}

void UnifiedWater::FormsReloaded()
{
	if (IsWaterDataReady() && !waterCache.Load(CacheIdentity()))
		logger::error("[Unified Water] Not every water cache could be built after the game loaded its data again; there distant water falls back to vanilla LOD");
}

uint64_t UnifiedWater::CacheIdentity()
{
	Util::Fnv1a hash;
	auto* dataHandler = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
	const auto add = [&](auto* mods, uint32_t count) {
		for (uint32_t i = 0; mods && i < count; ++i)
			if (mods[i])
				hash.Bytes(mods[i]->fileName);
	};
	add(dataHandler->GetLoadedMods(), dataHandler->GetLoadedModCount());
	add(dataHandler->GetLoadedLightMods(), dataHandler->GetLoadedLightModCount());
	return hash.Bytes(Plugin::VERSION.string()).Value();
}

void UnifiedWater::PostPostLoad()
{
	stl::detour_thunk<TES_SetWorldSpace>(REL::RelocationID(13170, 13315));
	stl::detour_thunk<TES_DestroySkyCell>(REL::RelocationID(20029, 20463));

	stl::write_thunk_call<TESWaterSystem_InitializeWater_SetWaterShaderMaterialParams>(REL::RelocationID(31388, 32179).address() + REL::Relocate(0x360, 0x3BC));
	stl::write_vfunc<0x4, BSWaterShaderMaterial_ComputeCRC32>(RE::VTABLE_BSWaterShaderMaterial[0]);

	stl::detour_thunk<BGSTerrainChunk_Attach>(REL::RelocationID(30934, 31737));

	stl::detour_thunk<BGSTerrainChunk_Detach>(REL::RelocationID(30936, 31739));

	stl::detour_thunk<TESWaterSystem_AddWater>(REL::RelocationID(31388, 32179));

	stl::detour_thunk<BGSTerrainNode_UpdateWaterMeshSubVisibility>(Util::VersionedRelocation::ResolveID(31059, 31846, 523588));

	Snapshot::RegisterCapture(&UnifiedWater::Capture);

	gWaterLOD = reinterpret_cast<RE::NiNode**>(REL::RelocationID(516171, 402322).address());

	logger::info("[Unified Water] Installed hooks");
}

namespace
{
	// Vanilla material CRC omits normal texture names, so distinct water forms can collide and
	// steal each other's Normals01/02/03. Fold texture-name hashes into CRC via this side channel —
	// never stash them in normalTexture1 (that used to null the pointer and kill BLEND_NORMALS scroll).
	thread_local uint32_t t_waterNormalTextureHash = 0;
	// Keyed to the material the hash was computed for, so another material's CRC on this thread cannot consume it.
	thread_local const RE::BSWaterShaderMaterial* t_pendingHashMaterial = nullptr;
}

void UnifiedWater::TESWaterSystem_InitializeWater_SetWaterShaderMaterialParams::thunk(RE::TESWaterForm* form, RE::BSWaterShaderMaterial* material)
{
	t_pendingHashMaterial = nullptr;

	func(form, material);

	uint32_t hash = Util::Fnv1a32::kOffset;
	auto addStrToHash = [&](const char* str) {
		for (auto p = reinterpret_cast<const unsigned char*>(str); *p; ++p) {
			hash ^= *p;
			hash *= Util::Fnv1a32::kPrime;
		}
	};

	addStrToHash(form->noiseTextures[0].textureName.c_str());
	addStrToHash(form->noiseTextures[1].textureName.c_str());
	addStrToHash(form->noiseTextures[2].textureName.c_str());
	addStrToHash(form->noiseTextures[3].textureName.c_str());
	t_waterNormalTextureHash = hash;
	t_pendingHashMaterial = material;
}

int32_t UnifiedWater::BSWaterShaderMaterial_ComputeCRC32::thunk(RE::BSWaterShaderMaterial* material, uint32_t srcHash)
{
	if (t_pendingHashMaterial == material) {
		srcHash ^= t_waterNormalTextureHash + (srcHash << 6) + (srcHash >> 2);
		t_pendingHashMaterial = nullptr;
	}
	return func(material, srcHash);
}

bool UnifiedWater::IsWaterDataReady() const
{
	return waterDataReady.load(std::memory_order_acquire);
}

bool UnifiedWater::InUse() const
{
	return IsWaterDataReady() && IsExteriorWorldspaceActive();
}

bool UnifiedWater::IsExteriorWorldspaceActive() const
{
	// Interior cells may still inherit stale exterior worldspace state during transitions
	return exteriorWorldspaceActive.load(std::memory_order_acquire) && !IsInteriorCellActive();
}

void UnifiedWater::Capture(Snapshot::Builder&)
{
	const auto& singleton = globals::features::unifiedWater;
	if (!singleton.IsWaterDataReady() || !singleton.gWaterLOD || !*singleton.gWaterLOD)
		return;
	// The world map shows the exterior's LOD even while the player is in an interior. The tiles below the root keep their own flags.
	const bool cull = !singleton.IsExteriorWorldspaceActive() && !Util::MenuState::Open(Util::MenuState::Menu::Map);
	if ((*singleton.gWaterLOD)->GetAppCulled() != cull)
		DrawcallLimitFix::WriteHidden(*singleton.gWaterLOD, cull);
}

void UnifiedWater::TES_SetWorldSpace::thunk(RE::TES* tes, RE::TESWorldSpace* worldSpace, bool isExterior)
{
	func(tes, worldSpace, isExterior);

	auto& singleton = globals::features::unifiedWater;
	singleton.exteriorWorldspaceActive.store(worldSpace && isExterior, std::memory_order_release);
}

void UnifiedWater::TES_DestroySkyCell::thunk(RE::TES* tes)
{
	func(tes);

	auto& singleton = globals::features::unifiedWater;
	singleton.exteriorWorldspaceActive.store(false, std::memory_order_release);
}

void UnifiedWater::BGSTerrainNode_UpdateWaterMeshSubVisibility::thunk(const RE::BGSTerrainNode* node, RE::BSMultiBoundNode* waterParent)
{
	if (!globals::features::unifiedWater.IsWaterDataReady()) {
		func(node, waterParent);
		return;
	}

	if (!node || !waterParent)
		return;

	if (node->GetLODLevel() != 4)
		return;

	const auto tes = CS_ENGINE_READ(TES, globals::game::tes);
	if (!tes || !tes->gridCells)
		return;

	const auto& gridCells = tes->gridCells;

	const int32_t offsetX = tes->currentGridX - static_cast<int32_t>(gridCells->length >> 1);
	const int32_t offsetY = tes->currentGridY - static_cast<int32_t>(gridCells->length >> 1);
	const int32_t length = static_cast<int32_t>(gridCells->length);

	for (const auto& child : waterParent->GetChildren()) {
		if (!child)
			continue;

		int32_t x, y;
		Util::WorldToCell(child->world.translate, x, y);

		x -= offsetX;
		y -= offsetY;

		bool cull = false;
		if (x >= 0 && y >= 0 && x < length && y < length) {
			RE::TESObjectCELL* cell = nullptr;
			if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
				// Skyrim 1.7 added a shared lock around the terrain-cell map lookup. Keep
				// the guard scoped to the lookup, matching the native function.
				static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
				const RE::BSReadLockGuard lock(*terrainCellMapLock);
				cell = gridCells->GetCell(x, y);
			} else {
				cell = gridCells->GetCell(x, y);
			}

			if (cell && cell->cellState.any(RE::TESObjectCELL::CellState::kAttached, static_cast<RE::TESObjectCELL::CellState>(6))) {
				// Keep LOD visible when a loaded dry cell has no active water to replace it
				cull = cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater);
			}
		}

		DrawcallLimitFix::WriteHidden(child.get(), cull);
	}
}

void UnifiedWater::BGSTerrainChunk_Attach::thunk(RE::BGSTerrainChunk* block)
{
	const auto waterSystem = CS_ENGINE_READ(Water, RE::TESWaterSystem::GetSingleton());
	const auto& singleton = globals::features::unifiedWater;

	std::vector<std::pair<RE::BSTriShape*, const WaterCache::Instruction*>> built;
	RE::NiPointer<RE::BSMultiBoundNode> water;
	// Keeps what `built` points to alive.
	std::shared_ptr<const std::vector<WaterCache::Instruction>> instructions;

	if (singleton.IsWaterDataReady() && block && block->doneLoading && !block->attached && block->chunk && block->waterNode) {
		// Keep terrain water alive while moving it out of its owning node
		water = block->waterNode;
		block->chunk->DetachChild2(water.get());
		water->local.translate = block->chunk->local.translate;

		RE::NiUpdateData updateData;
		water->UpdateUpwardPass(updateData);

		const auto node = block->terrainNode;
		const auto lodLevel = node->GetLODLevel();
		const auto worldSpace = block->terrainNode->manager->worldSpace;

		instructions = singleton.waterCache.GetInstructions(worldSpace, lodLevel, node->baseCellX, node->baseCellY);
		if (!instructions) {
			// Without tiles the chunk stays vanilla.
			block->chunk->AttachChild(water.get(), true);
			func(block);
			return;
		}

		// Detach by index because DetachChild mutates the child list
		auto count = water->GetChildren().size();
		while (count > 0) {
			const auto child = water->GetChildren()[count - 1];
			if (child) {
				waterSystem->RemoveWater(child.get());
			}
			water->DetachChildAt(--count);
		}

		for (const auto& instruction : *instructions) {
			RE::NiCloningProcess cloningProcess;

			RE::BSTriShape* shape = singleton.waterMesh->CreateClone(cloningProcess)->AsTriShape();

			const auto posX = (instruction.x - node->baseCellX) * 4096.0f + instruction.size * 2048.0f;
			const auto posY = (instruction.y - node->baseCellY) * 4096.0f + instruction.size * 2048.0f;
			shape->local.scale = static_cast<float>(instruction.size);
			shape->local.translate = { posX, posY, instruction.waterHeight };

			water->AttachChild(shape, true);
			built.emplace_back(shape, &instruction);

			block->waterAttached = true;
		}
	}

	func(block);

	if (built.empty() || !block->waterAttached)
		return;

	// Reserve up front so AddWater can't reallocate waterObjects mid-loop and free a buffer other threads may be iterating.
	{
		RE::BSSpinLockGuard guard(waterSystem->lock);
		waterSystem->waterObjects.reserve(waterSystem->waterObjects.size() + static_cast<std::uint32_t>(built.size()));
	}

	for (auto& [shape, instruction] : built) {
		{
			// Held across AddWater so no other thread can reuse this tile's reflection or normals, which keep raw pointers to its material
			RE::BSSpinLockGuard guard(waterSystem->lock);
			// Evicting inside AddWater would shift the entry indices recorded below
			RepairSharedMaterials(waterSystem, waterSystem->waterReflections, &RE::TESWaterObject::reflections);
			RepairSharedMaterials(waterSystem, waterSystem->waterNormals, &RE::TESWaterObject::normals);
			const auto firstNewReflection = waterSystem->waterReflections.size();
			const auto firstNewNormals = waterSystem->waterNormals.size();
			waterSystem->AddWater(shape, instruction->form.ptr, instruction->waterHeight, nullptr, true, false);

			// Remove from WaterSystem, will manage it ourselves
			if (!waterSystem->waterObjects.empty() && waterSystem->waterObjects.back()->shape.get() == shape) {
				const auto reflections = waterSystem->waterObjects.back()->reflections.get();
				const auto normals = waterSystem->waterObjects.back()->normals.get();
				waterSystem->waterObjects.pop_back();
				RemoveOrphanedEntry(waterSystem->waterReflections, reflections, firstNewReflection);
				RemoveOrphanedEntry(waterSystem->waterNormals, normals, firstNewNormals);
			}
		}

		if (const auto waterShaderProp = GetWaterShaderProperty(shape)) {
			REX::EnumSet waterFlags = static_cast<RE::BSWaterShaderProperty::WaterFlag>(0b10000100);
			waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kUseCubemapReflections;
			waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kUseReflections;
			if (instruction->form.ptr->flags.any(RE::TESWaterForm::Flag::kEnableFlowmap))
				waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kEnableFlowmap;
			if (instruction->form.ptr->flags.any(RE::TESWaterForm::Flag::kBlendNormals))
				waterFlags |= RE::BSWaterShaderProperty::WaterFlag::kBlendNormals;
			waterShaderProp->waterFlags = waterFlags;
		}
	}

	if (auto waterLOD = singleton.gWaterLOD; waterLOD && *waterLOD) {
		(*waterLOD)->AttachChild(water.get(), true);
	} else if (block->chunk) {
		// If the LOD root is unavailable, keep ownership on the chunk
		block->chunk->AttachChild(water.get(), true);
		block->waterAttached = false;
	} else {
		block->waterNode = nullptr;
		block->waterAttached = false;
	}
	waterSystem->Enable();
}

void UnifiedWater::BGSTerrainChunk_Detach::thunk(RE::BGSTerrainChunk* block)
{
	if (!block) {
		return;
	}
	if (!globals::features::unifiedWater.IsWaterDataReady()) {
		func(block);
		return;
	}

	auto water = block->waterNode;
	const bool wasWaterAttached = water && block->waterAttached;

	// Hide UW-managed water from vanilla detach so it does not delete it
	if (wasWaterAttached)
		block->waterNode = nullptr;

	func(block);

	if (wasWaterAttached) {
		// Drop generated child tiles before parking the reusable water node
		auto count = water->GetChildren().size();
		while (count > 0) {
			water->DetachChildAt(--count);
		}

		if (auto waterLOD = globals::features::unifiedWater.gWaterLOD; waterLOD && *waterLOD)
			(*waterLOD)->DetachChild(water.get());

		// Park water under the detached chunk so block->waterNode stays valid
		if (block->chunk) {
			block->chunk->AttachChild(water.get(), true);
			block->waterNode = water;
		} else {
			block->waterNode = nullptr;
		}

		block->waterAttached = false;
	}
}

#undef I18N_KEY_PREFIX
