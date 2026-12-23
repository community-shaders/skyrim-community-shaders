#include "TerrainHelper.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix.h"
#include "ShaderCache.h"
#include "Snapshot/Retire.h"
#include "State.h"
#include "Utils/NativeHooks.h"

namespace
{
	/**
	 * @brief A block to store. Its last holder may be a capture on any thread, and the last release of a texture runs the engine's
	 * destructor, so that goes to the main thread.
	 */
	std::shared_ptr<const TerrainHelper::ExtendedSlots> MakeSlots(TerrainHelper::ExtendedSlots&& a_slots)
	{
		return { new TerrainHelper::ExtendedSlots(std::move(a_slots)), [](TerrainHelper::ExtendedSlots* a_block) {
					for (auto& texture : a_block->parallax) {
						RE::NiPointer<RE::NiRefObject> reference(std::move(texture));
						if (reference && !Snapshot::Retire::ReleaseUnlessLast(reference))
							Snapshot::Retire::Gather(std::move(reference));
					}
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

struct THExtendedRendererState
{
	static constexpr uint32_t NumPSTextures = 6;
	static constexpr uint32_t FirstPSTexture = 92;

	uint32_t PSResourceModifiedBits = 0;
	std::array<ID3D11ShaderResourceView*, NumPSTextures> PSTexture;

	void SetPSTexture(size_t textureIndex, RE::BSGraphics::Texture* newTexture)
	{
		// Bound on the raw context: an engine texture's tripwire handle goes as the D3D11 view it wraps.
		ID3D11ShaderResourceView* resourceView = newTexture ? RenderGraph::Engine::Tripwire::Unwrap(newTexture->resourceView) : nullptr;

		PSTexture[textureIndex] = resourceView;
		PSResourceModifiedBits |= (1 << textureIndex);
	}

	THExtendedRendererState()
	{
		std::fill(PSTexture.begin(), PSTexture.end(), nullptr);
	}
} thExtendedRendererState;

ID3D11ShaderResourceView* TerrainHelper::GetDisplacementSRV(uint32_t layer) const
{
	return layer < THExtendedRendererState::NumPSTextures ? thExtendedRendererState.PSTexture[layer] : nullptr;
}

void TerrainHelper::SetShaderResources(ID3D11DeviceContext* a_context)
{
	uint32_t mask = thExtendedRendererState.PSResourceModifiedBits;

	if (mask == 0) [[likely]] {
		return;  // Nothing to update
	}

	constexpr uint32_t firstTexture = THExtendedRendererState::FirstPSTexture;
	auto& textures = thExtendedRendererState.PSTexture;

	while (mask) {
		// Find the position of the first set bit
		uint32_t batchStart = std::countr_zero(mask);

		// Count consecutive 1s starting from batchStart
		uint32_t shiftedMask = mask >> batchStart;
		uint32_t batchCount = std::countr_one(shiftedMask);

		a_context->PSSetShaderResources(
			firstTexture + batchStart,
			batchCount,
			&textures[batchStart]);

		// Clear the processed bits
		uint32_t clearMask = ((1u << batchCount) - 1u) << batchStart;
		mask &= ~clearMask;
	}

	thExtendedRendererState.PSResourceModifiedBits = 0;
}

std::shared_ptr<const TerrainHelper::ExtendedSlots> TerrainHelper::SlotsOf(uint32_t a_hashKey)
{
	const std::shared_lock lock(extendedSlotsMutex);
	const auto it = extendedSlots.find(a_hashKey);
	return it != extendedSlots.end() ? it->second : nullptr;
}

void TerrainHelper::BSLightingShader_SetupMaterial(RE::BSLightingShaderMaterialBase const* material)
{
	if (!enabled) {
		// terrain helper is not enabled
		return;
	}

	if (material == nullptr) {
		return;
	}

	// Read the slots in place under the shared lock: copying them would add and release a reference per texture on every draw.
	const std::shared_lock lock(extendedSlotsMutex);

	const auto it = extendedSlots.find(material->hashKey);
	if (it == extendedSlots.end()) {
		// hash does not exists
		return;
	}
	const auto& materialBase = *it->second;

	const auto state = globals::state;
	const auto& stateData = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData();

	state->permutationData.ExtraFeatureDescriptor &= ~uint(State::ExtraFeatureDescriptors::THLandHasDisplacement);

	// Populate extended slots
	// Bits 0-5 track individual texture displacement; THLandHasDisplacement (bit 9) tracks if any texture has displacement
	for (uint32_t textureI = 0; textureI < 6; ++textureI) {
		if (materialBase.parallax[textureI] != nullptr && materialBase.parallax[textureI] != stateData.defaultTextureNormalMap) {
			thExtendedRendererState.SetPSTexture(textureI, materialBase.parallax[textureI]->rendererTexture);
			state->permutationData.ExtraFeatureDescriptor |= 1 << textureI;
			state->permutationData.ExtraFeatureDescriptor |= uint(State::ExtraFeatureDescriptors::THLandHasDisplacement);
		} else {
			thExtendedRendererState.SetPSTexture(textureI, nullptr);
			state->permutationData.ExtraFeatureDescriptor &= ~(1 << textureI);
		}
	}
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

struct TH_BSLightingShader_SetupMaterial
{
	static void thunk(RE::BSLightingShader* shader, RE::BSLightingShaderMaterialBase const* material)
	{
		// A geometry with no resolvable material (e.g. a decal whose textures all
		// failed to load) can reach here with material == nullptr; the original
		// engine function dereferences it unconditionally.
		if (!material)
			return;

		func(shader, material);

		auto& terrainHelper = globals::features::terrainHelper;
		if (terrainHelper.loaded) {
			terrainHelper.BSLightingShader_SetupMaterial(material);
		}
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

void TerrainHelper::PostPostLoad()
{
	logger::info("[Terrain Helper] Hooking BSLightingShader::SetupMaterial");
	stl::write_vfunc<0x4, TH_BSLightingShader_SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
	NativeHooks::ReplacedBy<TH_BSLightingShader_SetupMaterial>("the landscape materials (Features/Landscape)");
}
