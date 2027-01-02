#include "TerrainHelper.h"

#include "Features/DrawcallLimitFix.h"
#include "Globals.h"
#include "Snapshot/Retire.h"

namespace
{
	/**
	 * @brief A block to store. Its last holder may be a capture on any thread, and the last release of a texture runs the engine's
	 * destructor, so that goes to the main thread.
	 */
	std::shared_ptr<const TerrainHelper::ExtendedSlots> MakeSlots(TerrainHelper::ExtendedSlots&& a_slots)
	{
		return { new TerrainHelper::ExtendedSlots(std::move(a_slots)), [](TerrainHelper::ExtendedSlots* a_block) {
					for (auto& texture : a_block->parallax)
						Snapshot::Retire::Release(std::move(texture));
					delete a_block;
				} };
	}
}

void TerrainHelper::DataLoaded()
{
	// Get the default landscape texture set for terrain helper
	const auto defaultLandTextureSet = RE::TESForm::LookupByEditorID<RE::BGSTextureSet>("LandscapeDefault");
	if (defaultLandTextureSet != nullptr) {
		logger::info("[Terrain Helper] LandscapeDefault EDID texture set found");
		defaultLandTextureID = defaultLandTextureSet->GetFormID();
		// only enable if TerrainHelper.esp is loaded
		enabled = true;
	} else {
		logger::warn("[Terrain Helper] LandscapeDefault EDID texture set from TerrainHelper.esp not found. Terrain helper is disabled.");
		enabled = false;
	}
}

bool TerrainHelper::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* land)
{
	if (!enabled) {
		// terrain helper is not enabled
		return false;
	}

	if (land == nullptr || land->loadedData == nullptr || land->loadedData->mesh[0] == nullptr) {
		// this is not terrain or vanilla material failed
		return false;
	}

	// Looked up by ID on each use: a data reload frees the forms kDataLoaded saw.
	auto* defaultLandTexture = RE::TESForm::LookupByID<RE::BGSTextureSet>(defaultLandTextureID);

	for (uint32_t quadI = 0; quadI < 4; ++quadI) {
		// Get hash key of vanilla material
		uint32_t hashKey = 0;
		const RE::BSShaderMaterial* material = nullptr;

		if (land->loadedData->mesh[quadI] == nullptr) {
			// continue if cannot find mesh
			continue;
		}

		const auto& children = land->loadedData->mesh[quadI]->GetChildren();
		auto geometry = children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
		if (geometry != nullptr) {
			const auto shaderProp = static_cast<RE::BSLightingShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (shaderProp != nullptr) {
				material = shaderProp->GetBaseMaterial();
				hashKey = material->hashKey;
			}
		}

		if (hashKey == 0) {
			// continue if cannot find hash key
			continue;
		}

		// Create array of texture sets (6 tiles)
		std::array<RE::BGSTextureSet*, 6> textureSets;
		auto defTexture = land->loadedData->defQuadTextures[quadI];
		if (defTexture != nullptr && defTexture->formID != 0) {
			textureSets[0] = Util::GetSeasonalSwap(defTexture->textureSet);
		} else {
			// this is a default texture
			textureSets[0] = Util::GetSeasonalSwap(defaultLandTexture);
		}
		for (uint32_t textureI = 0; textureI < 5; ++textureI) {
			auto curTexture = land->loadedData->quadTextures[quadI][textureI];
			if (curTexture == nullptr) {
				textureSets[textureI + 1] = nullptr;
				continue;
			}

			if (curTexture->formID == 0) {
				// this is a default texture
				textureSets[textureI + 1] = Util::GetSeasonalSwap(defaultLandTexture);
			} else {
				textureSets[textureI + 1] = Util::GetSeasonalSwap(land->loadedData->quadTextures[quadI][textureI]->textureSet);
			}
		}

		// Load the textures outside the lock, which draws and captures take
		ExtendedSlots block;
		std::array<bool, 6> named{};
		for (uint32_t textureI = 0; textureI < 6; ++textureI) {
			auto txSet = textureSets[textureI];
			if (txSet != nullptr && txSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(3)) != nullptr) {
				txSet->SetTexture(static_cast<RE::BSTextureSet::Texture>(3), block.parallax[textureI]);
				named[textureI] = true;
			}
		}

		// Assign textures to material. A layer that names none keeps what the hash had.
		std::shared_ptr<const ExtendedSlots> replaced;
		{
			const std::unique_lock lock(extendedSlotsMutex);
			auto& slots = extendedSlots[hashKey];
			for (uint32_t textureI = 0; slots && textureI < 6; ++textureI) {
				if (!named[textureI]) {
					block.parallax[textureI] = slots->parallax[textureI];
				}
			}
			if (!slots || slots->parallax != block.parallax) {
				replaced = std::exchange(slots, MakeSlots(std::move(block)));
			}
		}
		// The material may have been captured before its textures were here
		DrawcallLimitFix::NoteMaterialWritten(material);
	}

	return true;
}

std::shared_ptr<const TerrainHelper::ExtendedSlots> TerrainHelper::SlotsOf(uint32_t a_hashKey)
{
	const std::shared_lock lock(extendedSlotsMutex);
	const auto it = extendedSlots.find(a_hashKey);
	return it != extendedSlots.end() ? it->second : nullptr;
}

struct TH_TESObjectLAND_SetupMaterial
{
	static bool thunk(RE::TESObjectLAND* land)
	{
		bool result = func(land);

		auto& terrainHelper = globals::features::terrainHelper;
		if (result && terrainHelper.loaded) {
			terrainHelper.TESObjectLAND_SetupMaterial(land);
		}

		return result;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void TerrainHelper::Load()
{
	// Install TESObjectLAND hook early so TH is inner relative to TruePBR's PostPostLoad hook.
	// This ensures TH reads the vanilla material hashKey before TruePBR replaces it with a PBR material.
	// This intentionally matches TruePBR's REL::RelocationID(18368, 18791).
	logger::info("[Terrain Helper] Hooking TESObjectLAND");
	stl::detour_thunk<TH_TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
}
