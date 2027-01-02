#include "Features/Skin.h"

#include "CSEditor/EditorWindow.h"
#include "Globals.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <cmath>
#include <utility>

using namespace SkinMaterials;

void Skin::Invalidate()
{
	auto next = std::make_unique<Inputs>();
	next->settings = postedSettings = settings;
	next->revision = ++revision;
	next->materialFiles = materialFiles;
	next->textureFiles = textureFiles;
	next->editorOpen = editor.open;
	next->draftKey = editor.draftKey;
	next->material = editor.material;
	next->draftTarget = editor.draftTarget.key;
	next->character = editor.character;
	next->previewWetness = editor.previewWetness;
	postedInputs.Post(std::move(next));
}

void Skin::ReloadFiles(bool a_textures)
{
	++materialFiles;
	editorLibrary.Reload();
	if (a_textures) {
		++textureFiles;
		debugTextures.Reload();
	}
	Invalidate();
}

void Skin::TakeInputs()
{
	if (auto next = postedInputs.Take()) {
		if (next->materialFiles != inputs->materialFiles)
			library.Reload();
		if (next->textureFiles != inputs->textureFiles)
			textures.Reload();
		inputs = std::move(next);
	}
	characters = SkinCharacters::Get();
	finishedLoads = SkinFiles::FinishedLoads();
}

D3D11_SAMPLER_DESC Skin::DetailSamplerDesc()
{
	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_ANISOTROPIC;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	sampler.MaxAnisotropy = 16;
	sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	return sampler;
}

void Skin::DataLoaded()
{
	SkinFiles::Lane().Post(&SkinCharacters::Reload);
}

void Skin::ReloadResources()
{
	ReloadFiles(true);
	editor.thumbnailKey.clear();
	// Files may have been edited outside the game. Drafts without unsaved changes follow the files.
	if (!editor.draftKey.empty() && editor.draftKey == editor.key && !MaterialDirty())
		LoadMaterialDraft(editor.draftKey, false);
	RunJob([]() -> EditorResult {
		SkinCharacters::Reload();
		return [](Skin& a_skin) {
			auto& editor = a_skin.editor;
			if (!editor.draftTarget || a_skin.CharacterDirty())
				return;
			const auto characters = SkinCharacters::Get();
			const auto* saved = SkinCharacters::Find(*characters, editor.draftTarget.key);
			editor.character = editor.characterBaseline = saved ? saved->customization : SkinCharacters::Customization{};
			for (auto& draft : editor.undo)
				draft.character = editor.character;
			for (auto& draft : editor.redo)
				draft.character = editor.character;
			a_skin.Invalidate();
		};
	});
}

void Skin::GameReset()
{
	// References and their 3D are about to be replaced. Materials, character files and drafts do not depend on the save.
	actorWetness.clear();
	worldsEnded.fetch_add(1, std::memory_order_release);
}

void Skin::PostPostLoad()
{
	Snapshot::RegisterCapture(&Skin::Capture);
}

void Skin::Capture(Snapshot::Builder& a_builder)
{
	auto& skin = globals::features::skin;
	if (!skin.loaded)
		return;
	skin.TakeInputs();
	skin.CaptureWetness(a_builder);
	if (const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed); frame - skin.lastPrune >= 120) {
		skin.lastPrune = frame;
		skin.textures.Prune();
	}
}

bool Skin::SurfaceInputs::SameKeys(const SurfaceInputs& a_other) const
{
	return property == a_other.property && material == a_other.material && textureSet == a_other.textureSet && diffuse == a_other.diffuse &&
	       normal == a_other.normal && parent == a_other.parent && alpha == a_other.alpha && flags == a_other.flags && blending == a_other.blending &&
	       compatible == a_other.compatible && owner == a_other.owner;
}

Skin::Surface Skin::ReadSurface(RE::BSGeometry& a_geometry, RE::BSShaderProperty* a_property, const Surface& a_previous)
{
	SurfaceInputs surface{ .property = a_property, .parent = a_geometry.parent };
	if (const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get()) {
		surface.alpha = alpha;
		surface.blending = alpha->GetAlphaBlending();
	}
	RE::Actor* owner = nullptr;
	if (a_property) {
		surface.flags = a_property->flags.underlying();
		surface.material = a_property->material;
		surface.compatible = SkinMaterials::IsCompatible(a_property);
	}
	if (surface.compatible) {
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property->material);
		surface.textureSet = material->textureSet.get();
		surface.diffuse = material->diffuseTexture.get();
		surface.normal = material->normalTexture.get();
		if (owner = SkinSurfaces::Owner(&a_geometry); owner)
			surface.owner = owner->GetHandle();
	}
	if (a_previous && a_previous->SameKeys(surface))
		return a_previous;
	if (surface.compatible) {
		surface.overlay = SkinSurfaces::IsRaceMenuOverlay(&a_geometry, a_property);
		surface.head = SkinSurfaces::IsHead(&a_geometry);
		surface.thickness = SkinSurfaces::HasThickness(a_property);
		auto keys = SkinSurfaces::TextureKeys(a_property);
		surface.diffuseKey = std::move(keys.diffuse);
		surface.normalKey = std::move(keys.normal);
		surface.target = SkinCharacters::TargetOf(owner).key;
	}
	return std::make_shared<const SurfaceInputs>(std::move(surface));
}

SkinLibrary::Pointer Skin::Materials::Find(const std::string& a_key)
{
	static const auto none = std::make_shared<const SkinLibrary::Entry>();
	if (a_key.empty())
		return none;
	auto entry = files.Find(a_key, waiting);
	return entry ? entry : none;
}

SkinMaterials::Material Skin::Materials::Base(const std::string& a_key)
{
	if (editorOpen && !a_key.empty() && a_key == draftKey)
		return Apply({}, draft);
	const auto entry = Find(a_key);
	return entry->definition.status == Status::Valid ? entry->definition.material : SkinMaterials::Material{};
}

bool Skin::Materials::HasMaterialOverride(const std::string& a_key)
{
	if (a_key.empty())
		return false;
	if (editorOpen && a_key == draftKey)
		return !draft.Empty();
	const auto entry = Find(a_key);
	return entry->definition.status == Status::Valid && !entry->definition.material.Empty();
}

bool Skin::Materials::HasOverride(const std::string& a_key, const SkinCharacters::Customization* a_customization)
{
	if (HasMaterialOverride(a_key))
		return true;
	if (!a_customization || a_key.empty())
		return false;
	const auto found = a_customization->materials.find(a_key);
	return found != a_customization->materials.end() && !found->second.Empty();
}

std::string Skin::Materials::ActiveKey(const std::string& a_diffuseKey, const std::string& a_normalKey, const SkinCharacters::Customization* a_customization)
{
	if (!a_normalKey.empty() && HasOverride(a_normalKey, a_customization))
		return a_normalKey;
	if (!a_diffuseKey.empty() && HasOverride(a_diffuseKey, a_customization))
		return a_diffuseKey;
	return !a_diffuseKey.empty() ? a_diffuseKey : a_normalKey;
}

SkinMaterials::Material Skin::Materials::Compose(const std::string& a_key, const SkinCharacters::Customization* a_customization)
{
	auto material = Base(a_key);
	if (!a_customization)
		return material;
	material = Apply(material, ScalarsOnly(a_customization->all));
	if (const auto found = a_customization->materials.find(a_key); found != a_customization->materials.end())
		material = Apply(material, found->second);
	return material;
}

const SkinCharacters::Customization* Skin::EditorCustomization() const
{
	return editor.draftTarget ? &editor.character : nullptr;
}

void Skin::Prepass()
{
	TakeEditorResults();
	const bool open = EditorWindow::GetSingleton()->open;
	if (editor.open != open) {
		// Drafts preview only while the editor is open.
		editor.open = open;
		if (!open)
			editor.previewWetness = -1;
		Invalidate();
	} else if (settings != postedSettings) {
		// Something other than this feature's own page changed them.
		Invalidate();
	}
}

Skin::SkinData Skin::MakeData(const Settings& a_settings, const SkinMaterials::Material& a_material, bool a_head)
{
	auto p = a_material.parameters;
	const auto fields = ParameterTable();
	for (size_t i = 0; i < fields.size(); ++i) {
		const auto& field = fields[i];
		auto& value = p.values[i];
		value = std::isfinite(value) ? std::clamp(value, field.minimum, field.maximum) : field.initial;
	}
	SkinData data{};
	data.skinParams = float4{ p[Parameter::Roughness], p[Parameter::SecondaryRoughness], p[Parameter::SpecularTextureMultiplier], float(a_settings.EnableSkin) };
	data.skinParams2 = float4{ p[Parameter::SecondarySpecularStrength], a_settings.ExtraSkinWetness, p[Parameter::Reflectance], p[Parameter::BaseColorMultiplier] };
	const float bodyTiling = a_head ? 1.0f : p[Parameter::BodyTilingMultiplier];
	data.skinDetailParams = float4{ p[Parameter::DetailTiling] * bodyTiling, bodyTiling, p[Parameter::DetailStrength], float(p[Parameter::DetailEnabled] != 0) };
	data.sssParams = float4{ p[Parameter::Transmission], p[Parameter::TransmissionDepth], p[Parameter::SSSAmount], p[Parameter::TransmissionEnabled] };
	data.fuzzParams = float4{ p[Parameter::Fuzz], p[Parameter::FuzzRoughness], p[Parameter::FuzzF0], p[Parameter::ExtraEdgeRoughness] };
	data.physicalParams = float4{ p[Parameter::PhysicalMainRoughnessMultiplier], p[Parameter::PhysicalSecondRoughnessMultiplier], p[Parameter::PhysicalSpecularStrength], p[Parameter::WetResponse] };
	data.wetParams = a_settings.WetParams;
	return data;
}

Skin::SkinData Skin::GetCommonBufferData()
{
	return MakeData(settings, Resolve({}, settings.DefaultProfile), false);
}

Skin::GeometryMaterial Skin::ResolveMaterial(const SurfaceInputs& a_surface)
{
	ThreadSide::ExpectGame("Advanced Skin's materials");
	GeometryMaterial result;
	auto effective = Resolve({}, inputs->settings.DefaultProfile);
	if (!a_surface.compatible || a_surface.overlay) {
		result.profile = MakeData(inputs->settings, effective, false);
		result.profile.skinParams.w = 0;
		return result;
	}
	std::string activeKey;
	const auto texture = [&](const std::string& a_path) { return a_path.empty() ? TextureCache::Pointer{} : textures.Find(a_path, result.waiting); };
	try {
		Materials materials{ library, inputs->editorOpen, inputs->draftKey, inputs->material };
		const SkinCharacters::Customization* customization = nullptr;
		if (!a_surface.target.empty()) {
			if (inputs->editorOpen && a_surface.target == inputs->draftTarget)
				customization = &inputs->character;
			else if (const auto* character = SkinCharacters::Find(*characters, a_surface.target))
				customization = &character->customization;
		}
		activeKey = materials.ActiveKey(a_surface.diffuseKey, a_surface.normalKey, customization);
		effective = Resolve(materials.Compose(activeKey, customization), inputs->settings.DefaultProfile);
		result.waiting = materials.waiting;
		for (size_t i = 0; i < result.textures.size(); ++i) {
			try {
				result.textures[i] = texture(NormalizeTexturePath(effective.textures[i]));
			} catch (const std::exception&) {
				// A path that is no texture path counts as no texture.
			}
		}
		if (effective.textures[2].empty())
			result.textures[2] = texture(inputs->settings.DetailTexture);
	} catch (const std::exception&) {
		effective = Resolve({}, inputs->settings.DefaultProfile);
	}
	result.profile = MakeData(inputs->settings, effective, a_surface.head);
	result.materialFlags = float4{ float(bool(result.View(0))), float(bool(result.View(1))),
		float(result.textures[2] && result.textures[2]->reconstructNormal), float(a_surface.thickness) };
	if (!result.View(2))
		result.profile.skinDetailParams.w = 0;
	if (inputs->editorOpen && inputs->previewWetness >= 0 &&
		((!inputs->draftKey.empty() && (activeKey == inputs->draftKey || a_surface.diffuseKey == inputs->draftKey || a_surface.normalKey == inputs->draftKey)) ||
			(!a_surface.target.empty() && a_surface.target == inputs->draftTarget)))
		result.previewWetness = inputs->previewWetness;
	return result;
}
