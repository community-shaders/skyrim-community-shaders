#include "BSLightingShaderMaterialPBR.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix.h"

#include "TruePBR.h"

/** @brief True when textureSet is non-null and its NiRTTI derives from BSTextureSet. */
static bool IsValidTextureSet(const RE::BSTextureSet* textureSet)
{
	if (textureSet == nullptr) {
		return false;
	}

	static const auto* textureSetRTTI = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
	const RE::NiRTTI* rtti = textureSet->GetRTTI();
	return rtti != nullptr && rtti->IsKindOf(textureSetRTTI);
}

/** @brief Drops textureSet unless its NiRTTI derives from BSTextureSet; malformed meshes can link any block, and calling BSTextureSet virtuals on it is a CTD. */
static void DiscardMislinkedTextureSet(RE::NiPointer<RE::BSTextureSet>& textureSet)
{
	if (!IsValidTextureSet(textureSet.get())) {
		textureSet.reset();
	}
}

BSLightingShaderMaterialPBR::~BSLightingShaderMaterialPBR()
{
	std::lock_guard lock(AllMutex);
	All.erase(this);
}

BSLightingShaderMaterialPBR* BSLightingShaderMaterialPBR::Make()
{
	auto* scrapHeap = globals::game::memoryManager->GetThreadScrapHeap();
	auto* material = static_cast<BSLightingShaderMaterialPBR*>(scrapHeap->Allocate(sizeof(BSLightingShaderMaterialPBR), 8));
	if (material) {
		std::memset(static_cast<void*>(material), 0, sizeof(BSLightingShaderMaterialPBR));
		std::construct_at(material);
	}
	return material;
}

RE::BSShaderMaterial* BSLightingShaderMaterialPBR::Create()
{
	// Must use regular heap (not scrap heap like Make()). BSLightingShaderProperty::LinkObject
	// calls ScrapHeap::Free() after LinkMaterial — if Create() used scrap heap, it would pop
	// the canonical off the stack, causing immediate use-after-free in property->material.
	return new BSLightingShaderMaterialPBR();
}

void BSLightingShaderMaterialPBR::CopyMembers(RE::BSShaderMaterial* that)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	BSLightingShaderMaterialBase::CopyMembers(that);

	auto* pbrThat = static_cast<BSLightingShaderMaterialPBR*>(that);

	loadedWithFeature = pbrThat->loadedWithFeature;
	pbrFlags = pbrThat->pbrFlags;
	nifThinSurfaceFlags = pbrThat->nifThinSurfaceFlags;
	subsurfaceBalance = pbrThat->subsurfaceBalance;
	thinSurfaceParameters = pbrThat->thinSurfaceParameters;
	coatRoughness = pbrThat->coatRoughness;
	coatSpecularLevel = pbrThat->coatSpecularLevel;
	fuzzColor = pbrThat->fuzzColor;
	fuzzWeight = pbrThat->fuzzWeight;
	fuzzRoughness = pbrThat->fuzzRoughness;
	fuzzRoughnessTexture = pbrThat->fuzzRoughnessTexture;
	glintParameters = pbrThat->glintParameters;
	projectedMaterialBaseColorScale = pbrThat->projectedMaterialBaseColorScale;
	projectedMaterialRoughness = pbrThat->projectedMaterialRoughness;
	projectedMaterialSpecularLevel = pbrThat->projectedMaterialSpecularLevel;
	projectedMaterialGlintParameters = pbrThat->projectedMaterialGlintParameters;

	rmaosTexture = pbrThat->rmaosTexture;
	emissiveTexture = pbrThat->emissiveTexture;
	displacementTexture = pbrThat->displacementTexture;
	featuresTexture0 = pbrThat->featuresTexture0;
	featuresTexture1 = pbrThat->featuresTexture1;

	std::lock_guard lock(AllMutex);
	All[this] = All[pbrThat];
}

std::uint32_t BSLightingShaderMaterialPBR::ComputeCRC32(uint32_t srcHash)
{
	struct HashContainer
	{
		uint32_t pbrFlags = 0;
		uint32_t nifThinSurfaceFlags = 0;
		uint32_t hasNifThinSurfaceParameters = 0;
		uint32_t hasNifFuzzParameters = 0;
		uint32_t fuzzRoughnessTexture = 0;
		float subsurfaceBalance = 0.75f;
		std::array<float, 3> thinSurfaceParameters = { 0.5f, 0.5f, 1.f };
		float coatRoughness = 0.f;
		float coatSpecularLevel = 0.f;
		std::array<float, 3> fuzzColor = { 0.f, 0.f, 0.f };
		float fuzzWeight = 0.f;
		float fuzzRoughness = -1.f;
		float screenSpaceScale = 0.f;
		float logMicrofacetDensity = 0.f;
		float microfacetRoughness = 0.f;
		float densityRandomization = 0.f;
		std::array<float, 3> projectedMaterialBaseColorScale = { 0.f, 0.f, 0.f };
		float projectedMaterialRoughness = 0.f;
		float projectedMaterialSpecularLevel = 0.f;
		float projectedMaterialScreenSpaceScale = 0.f;
		float projectedMaterialLogMicrofacetDensity = 0.f;
		float projectedMaterialMicrofacetRoughness = 0.f;
		float projectedMaterialDensityRandomization = 0.f;
		uint32_t rmaodHash = 0;
		uint32_t emissiveHash = 0;
		uint32_t displacementHash = 0;
		uint32_t features0Hash = 0;
		uint32_t features1Hash = 0;
		uint32_t baseHash = 0;
	} hashes;

	hashes.pbrFlags = pbrFlags.underlying();
	hashes.nifThinSurfaceFlags = nifThinSurfaceFlags.underlying();

	{
		std::lock_guard lock(AllMutex);
		if (const auto it = All.find(this); it != All.end()) {
			hashes.hasNifThinSurfaceParameters = it->second.nifThinSurfaceParameters.has_value();
			hashes.hasNifFuzzParameters = it->second.nifFuzzParameters.has_value();
		}
	}

	hashes.fuzzRoughnessTexture = fuzzRoughnessTexture;
	hashes.subsurfaceBalance = subsurfaceBalance;
	hashes.thinSurfaceParameters = thinSurfaceParameters;
	hashes.coatRoughness = coatRoughness * 100.f;
	hashes.coatSpecularLevel = coatSpecularLevel * 100.f;
	hashes.fuzzColor[0] = fuzzColor[0] * 100.f;
	hashes.fuzzColor[1] = fuzzColor[1] * 100.f;
	hashes.fuzzColor[2] = fuzzColor[2] * 100.f;
	hashes.fuzzWeight = fuzzWeight * 100.f;
	hashes.fuzzRoughness = GetFuzzRoughness() * 100.f;
	hashes.screenSpaceScale = glintParameters.screenSpaceScale * 100.f;
	hashes.logMicrofacetDensity = glintParameters.logMicrofacetDensity * 100.f;
	hashes.microfacetRoughness = glintParameters.microfacetRoughness * 100.f;
	hashes.densityRandomization = glintParameters.densityRandomization * 100.f;
	hashes.projectedMaterialBaseColorScale[0] = projectedMaterialBaseColorScale[0] * 100.f;
	hashes.projectedMaterialBaseColorScale[1] = projectedMaterialBaseColorScale[1] * 100.f;
	hashes.projectedMaterialBaseColorScale[2] = projectedMaterialBaseColorScale[2] * 100.f;
	hashes.projectedMaterialRoughness = projectedMaterialRoughness * 100.f;
	hashes.projectedMaterialSpecularLevel = projectedMaterialSpecularLevel * 100.f;
	hashes.projectedMaterialScreenSpaceScale = projectedMaterialGlintParameters.screenSpaceScale * 100.f;
	hashes.projectedMaterialLogMicrofacetDensity = projectedMaterialGlintParameters.logMicrofacetDensity * 100.f;
	hashes.projectedMaterialMicrofacetRoughness = projectedMaterialGlintParameters.microfacetRoughness * 100.f;
	hashes.projectedMaterialDensityRandomization = projectedMaterialGlintParameters.densityRandomization * 100.f;

	DiscardMislinkedTextureSet(textureSet);
	if (textureSet != nullptr) {
		hashes.rmaodHash = RE::BSCRC32<const char*>()(textureSet->GetTexturePath(RmaosTexture));
		hashes.emissiveHash = RE::BSCRC32<const char*>()(textureSet->GetTexturePath(EmissiveTexture));
		hashes.displacementHash = RE::BSCRC32<const char*>()(textureSet->GetTexturePath(DisplacementTexture));
		hashes.features0Hash = RE::BSCRC32<const char*>()(textureSet->GetTexturePath(FeaturesTexture0));
		hashes.features1Hash = RE::BSCRC32<const char*>()(textureSet->GetTexturePath(FeaturesTexture1));
	}

	hashes.baseHash = BSLightingShaderMaterialBase::ComputeCRC32(srcHash);

	return RE::detail::GenerateCRC32({ reinterpret_cast<const std::uint8_t*>(&hashes), sizeof(HashContainer) });
}

RE::BSShaderMaterial::Feature BSLightingShaderMaterialPBR::GetFeature() const
{
	return RE::BSShaderMaterial::Feature::kDefault;
	//return FEATURE;
}

void BSLightingShaderMaterialPBR::ApplyTextureSetData(const TruePBR::PBRTextureSetData& textureSetData)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	specularColorScale = textureSetData.roughnessScale;
	specularPower = textureSetData.specularLevel;
	rimLightPower = textureSetData.displacementScale;
	subsurfaceBalance = std::clamp(textureSetData.subsurfaceBalance, 0.f, 1.f);

	pbrFlags.reset(PBRFlags::ThinSurface, PBRFlags::Foliage);
	pbrFlags.set(nifThinSurfaceFlags.get());

	if (textureSetData.thinSurface) {
		pbrFlags.set(PBRFlags::ThinSurface);
	}

	if (textureSetData.foliage) {
		pbrFlags.set(PBRFlags::Foliage);
	}

	thinSurfaceParameters = { std::clamp(textureSetData.thinSurfaceSpecularWeight, 0.f, 1.f),
		std::clamp(textureSetData.thinSurfaceBackSpecularWeight, 0.f, 1.f),
		std::clamp(textureSetData.thinSurfaceBackRoughnessScale, 0.f, 3.f) };

	if (pbrFlags.any(PBRFlags::TwoLayer)) {
		specularColor = textureSetData.coatColor;
		subSurfaceLightRolloff = textureSetData.coatStrength;
		coatRoughness = textureSetData.coatRoughness;
		coatSpecularLevel = textureSetData.coatSpecularLevel;
	} else {
		if (pbrFlags.any(PBRFlags::Subsurface)) {
			specularColor = textureSetData.subsurfaceColor;
			subSurfaceLightRolloff = textureSetData.subsurfaceOpacity;
		}

		if (pbrFlags.any(PBRFlags::Fuzz)) {
			fuzzColor = textureSetData.fuzzColor;
			fuzzWeight = textureSetData.fuzzWeight;
			fuzzRoughness = textureSetData.fuzzRoughness;
			fuzzRoughnessTexture = textureSetData.fuzzRoughnessTexture;
		}
	}

	glintParameters = textureSetData.glintParameters;

	std::lock_guard lock(AllMutex);
	if (const auto it = All.find(this); it != All.end() && it->second.nifThinSurfaceParameters) {
		ApplyNifThinSurfaceParameters(*it->second.nifThinSurfaceParameters);
	}

	if (const auto it = All.find(this); it != All.end() && it->second.nifFuzzParameters) {
		ApplyNifFuzzParameters(*it->second.nifFuzzParameters);
	}
}

bool BSLightingShaderMaterialPBR::ApplyNifFuzzParameters(std::span<const float> parameters)
{
	if (parameters.size() != 2 || std::ranges::any_of(parameters, [](float value) { return !std::isfinite(value); })) {
		return false;
	}

	const float roughness = parameters[0];
	const float useRoughnessTexture = parameters[1];
	if (useRoughnessTexture != 0.f && useRoughnessTexture != 1.f) {
		return false;
	}

	fuzzRoughness = roughness < 0.f ? -1.f : std::min(roughness, 1.f);
	fuzzRoughnessTexture = useRoughnessTexture == 1.f;
	std::lock_guard lock(AllMutex);
	All[this].nifFuzzParameters = std::array{ fuzzRoughness, useRoughnessTexture };

	return true;
}

bool BSLightingShaderMaterialPBR::ApplyNifThinSurfaceParameters(std::span<const float> parameters)
{
	if (parameters.size() != 4 || std::ranges::any_of(parameters, [](float value) { return !std::isfinite(value); })) {
		return false;
	}

	subsurfaceBalance = std::clamp(parameters[0], 0.f, 1.f);
	thinSurfaceParameters = { std::clamp(parameters[1], 0.f, 1.f),
		std::clamp(parameters[2], 0.f, 1.f),
		std::clamp(parameters[3], 0.f, 3.f) };
	std::lock_guard lock(AllMutex);
	All[this].nifThinSurfaceParameters = std::array{ subsurfaceBalance, thinSurfaceParameters[0], thinSurfaceParameters[1], thinSurfaceParameters[2] };

	return true;
}

void BSLightingShaderMaterialPBR::ApplyMaterialObjectData(const TruePBR::PBRMaterialObjectData& materialObjectData)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	projectedMaterialBaseColorScale = materialObjectData.baseColorScale;
	projectedMaterialRoughness = materialObjectData.roughness;
	projectedMaterialSpecularLevel = materialObjectData.specularLevel;
	projectedMaterialGlintParameters = materialObjectData.glintParameters;
}

void BSLightingShaderMaterialPBR::ClearMaterialObjectData()
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	projectedMaterialBaseColorScale = { 1.f, 1.f, 1.f };
	projectedMaterialRoughness = 1.f;
	projectedMaterialSpecularLevel = 0.04f;
	projectedMaterialGlintParameters = GlintParameters{};
}

void BSLightingShaderMaterialPBR::OnLoadTextureSet(std::uint64_t arg1, RE::BSTextureSet* inTextureSet)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	const auto& stateData = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();

	if (diffuseTexture == nullptr || diffuseTexture == stateData.defaultTextureNormalMap) {
		if (!IsValidTextureSet(inTextureSet)) {
			inTextureSet = nullptr;
		}
		BSLightingShaderMaterialBase::OnLoadTextureSet(arg1, inTextureSet);

		auto* lock = reinterpret_cast<volatile long*>(&textureSetLock);
		while (_InterlockedCompareExchange(lock, 1, 0)) {
			Sleep(0);
		}
		_mm_mfence();

		if (inTextureSet != nullptr) {
			textureSet = RE::NiPointer(inTextureSet);
		}
		DiscardMislinkedTextureSet(textureSet);
		if (textureSet != nullptr) {
			textureSet->SetTexture(RmaosTexture, rmaosTexture);
			textureSet->SetTexture(EmissiveTexture, emissiveTexture);
			textureSet->SetTexture(DisplacementTexture, displacementTexture);
			textureSet->SetTexture(FeaturesTexture0, featuresTexture0);
			textureSet->SetTexture(FeaturesTexture1, featuresTexture1);

			auto* bgsTextureSet = globals::features::truePBR.currentTextureSet;
			if (bgsTextureSet == nullptr) {
				bgsTextureSet = skyrim_cast<RE::BGSTextureSet*>(inTextureSet);
			}
			if (bgsTextureSet) {
				auto* textureSetData = globals::features::truePBR.GetPBRTextureSetData(bgsTextureSet);
				std::lock_guard allLock(AllMutex);
				if (textureSetData) {
					ApplyTextureSetData(*textureSetData);
					All[this].textureSetData = textureSetData;
				} else if (const auto it = All.find(this); it != All.end()) {
					it->second.textureSetData = nullptr;
					it->second.nifThinSurfaceParameters.reset();
				}
			}
		}

		if (lock != nullptr) {
			*lock = 0;
			_mm_mfence();
		}
	}
}

void BSLightingShaderMaterialPBR::ClearTextures()
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	BSLightingShaderMaterialBase::ClearTextures();
	rmaosTexture.reset();
	emissiveTexture.reset();
	displacementTexture.reset();
	featuresTexture0.reset();
	featuresTexture1.reset();
}

void BSLightingShaderMaterialPBR::ReceiveValuesFromRootMaterial(bool skinned, bool rimLighting, bool softLighting, bool backLighting, bool MSN, const char* rootName, const char* geometryName)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	BSLightingShaderMaterialBase::ReceiveValuesFromRootMaterial(skinned, rimLighting, softLighting, backLighting, MSN, rootName, geometryName);
	const auto& stateData = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState)->GetRuntimeData();
	if (rmaosTexture == nullptr) {
		rmaosTexture = stateData.defaultTextureWhite;
	}
	if (emissiveTexture == nullptr) {
		emissiveTexture = stateData.defaultTextureBlack;
	}
	if (displacementTexture == nullptr) {
		displacementTexture = stateData.defaultTextureBlack;
	}
	if (featuresTexture0 == nullptr) {
		featuresTexture0 = stateData.defaultTextureWhite;
	}
	if (featuresTexture1 == nullptr) {
		featuresTexture1 = stateData.defaultTextureWhite;
	}
}

uint32_t BSLightingShaderMaterialPBR::GetTextures(RE::NiSourceTexture** textures)
{
	uint32_t textureIndex = 0;
	if (diffuseTexture != nullptr) {
		textures[textureIndex++] = diffuseTexture.get();
	}
	if (normalTexture != nullptr) {
		textures[textureIndex++] = normalTexture.get();
	}
	if (rimSoftLightingTexture != nullptr) {
		textures[textureIndex++] = rimSoftLightingTexture.get();
	}
	if (specularBackLightingTexture != nullptr) {
		textures[textureIndex++] = specularBackLightingTexture.get();
	}
	if (rmaosTexture != nullptr) {
		textures[textureIndex++] = rmaosTexture.get();
	}
	if (emissiveTexture != nullptr) {
		textures[textureIndex++] = emissiveTexture.get();
	}
	if (displacementTexture != nullptr) {
		textures[textureIndex++] = displacementTexture.get();
	}
	if (featuresTexture0 != nullptr) {
		textures[textureIndex++] = featuresTexture0.get();
	}
	if (featuresTexture1 != nullptr) {
		textures[textureIndex++] = featuresTexture1.get();
	}

	return textureIndex;
}

void BSLightingShaderMaterialPBR::LoadBinary(RE::NiStream& stream)
{
	// DCLF's material records follow the material's writes (MaterialSources).
	const DrawcallLimitFix::MaterialWriteScope written{ this };
	BSLightingShaderMaterialBase::LoadBinary(stream);

	if (loadedWithFeature == RE::BSLightingShaderMaterial::Feature::kMultilayerParallax) {
		std::array<float, 4> parameters;
		stream.iStr->read(parameters.data(), 4);

		coatRoughness = parameters[0];
		coatSpecularLevel = parameters[1];

		fuzzColor = { parameters[0],
			parameters[1],
			parameters[2] };
		fuzzWeight = parameters[3];

		glintParameters.screenSpaceScale = parameters[0];
		glintParameters.logMicrofacetDensity = parameters[1];
		glintParameters.microfacetRoughness = parameters[2];
		glintParameters.densityRandomization = parameters[3];

		if (stream.header.version > 0x4A) {
			// Environment Map Scale below 1 is the fuzz roughness; the default of 1 keeps base roughness.
			float environmentMapScale;
			stream.iStr->read(&environmentMapScale, 1);
			fuzzRoughness = environmentMapScale < 1.f ? environmentMapScale : -1.f;
		}
	}
}

float BSLightingShaderMaterialPBR::GetRoughnessScale() const
{
	return specularColorScale;
}

float BSLightingShaderMaterialPBR::GetSpecularLevel() const
{
	return specularPower;
}

float BSLightingShaderMaterialPBR::GetDisplacementScale() const
{
	return rimLightPower;
}

const RE::NiColor& BSLightingShaderMaterialPBR::GetSubsurfaceColor() const
{
	return specularColor;
}

float BSLightingShaderMaterialPBR::GetSubsurfaceOpacity() const
{
	return subSurfaceLightRolloff;
}

float BSLightingShaderMaterialPBR::GetSubsurfaceBalance() const
{
	return subsurfaceBalance;
}

const std::array<float, 3>& BSLightingShaderMaterialPBR::GetThinSurfaceParameters() const
{
	return thinSurfaceParameters;
}

const RE::NiColor& BSLightingShaderMaterialPBR::GetCoatColor() const
{
	return specularColor;
}

float BSLightingShaderMaterialPBR::GetCoatStrength() const
{
	return subSurfaceLightRolloff;
}

float BSLightingShaderMaterialPBR::GetCoatRoughness() const
{
	return coatRoughness;
}

float BSLightingShaderMaterialPBR::GetCoatSpecularLevel() const
{
	return coatSpecularLevel;
}

const std::array<float, 3>& BSLightingShaderMaterialPBR::GetProjectedMaterialBaseColorScale() const
{
	return projectedMaterialBaseColorScale;
}

float BSLightingShaderMaterialPBR::GetProjectedMaterialRoughness() const
{
	return projectedMaterialRoughness;
}

float BSLightingShaderMaterialPBR::GetProjectedMaterialSpecularLevel() const
{
	return projectedMaterialSpecularLevel;
}

const GlintParameters& BSLightingShaderMaterialPBR::GetProjectedMaterialGlintParameters() const
{
	return projectedMaterialGlintParameters;
}

const RE::NiColor& BSLightingShaderMaterialPBR::GetFuzzColor() const
{
	return fuzzColor;
}

float BSLightingShaderMaterialPBR::GetFuzzWeight() const
{
	return fuzzWeight;
}

float BSLightingShaderMaterialPBR::GetFuzzRoughness() const
{
	return std::isfinite(fuzzRoughness) && fuzzRoughness >= 0.f ? std::min(fuzzRoughness, 1.f) : -1.f;
}

const GlintParameters& BSLightingShaderMaterialPBR::GetGlintParameters() const
{
	return glintParameters;
}
