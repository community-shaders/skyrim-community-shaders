#include "Features/Skin.h"

#include "CSEditor/EditorWindow.h"
#include "Globals.h"
#include "State.h"

#include <cmath>

using namespace SkinMaterials;

void Skin::Invalidate(bool a_resources)
{
	++revision;
	if (a_resources) {
		textures.clear();
		library.clear();
		overlayQueue.Reset();
		pendingOverlays = {};
		faceTints = {};
		playerLayers.clear();
		for (auto& [geometry, entry] : geometries) {
			entry.textures = {};
			entry.overlays.reset();
			entry.previousPaint = {};
		}
	}
}

void Skin::SetupResources()
{
	std::lock_guard lock(mutex);
	RestoreSampler();
	detailSampler = nullptr;
	PerGeometryCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<PerGeometryData>(), "Skin::PerGeometryCB");
	perGeometryUploaded = false;
	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_ANISOTROPIC;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	sampler.MaxAnisotropy = 16;
	sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&sampler, detailSampler.put()));
	Invalidate(true);
}

void Skin::DataLoaded()
{
	std::lock_guard lock(mutex);
	SkinCharacters::Reload();
	Invalidate(true);
}

void Skin::ReloadResources()
{
	std::lock_guard lock(mutex);
	SkinCharacters::Reload();
	Invalidate(true);
	editor.thumbnailKey.clear();
	editor.overlayBrowser.indexed = false;
	// Files may have been edited outside the game. Drafts without unsaved changes follow the files.
	if (!editor.draftKey.empty() && !MaterialDirty())
		LoadMaterialDraft(editor.draftKey, false);
	if (editor.draftTarget && !CharacterDirty()) {
		const auto* saved = SkinCharacters::Find(*SkinCharacters::Get(), editor.draftTarget.key);
		editor.character = editor.characterBaseline = saved ? saved->customization : SkinCharacters::Customization{};
		for (auto& draft : editor.undo)
			draft.character = editor.character;
		for (auto& draft : editor.redo)
			draft.character = editor.character;
	}
}

void Skin::GameReset()
{
	std::lock_guard lock(mutex);
	// References and their 3D are about to be replaced. Materials, character files and drafts do not depend on the save.
	geometries.clear();
	actorWetnessMap.clear();
	pendingViews = {};
	pendingOverlays = {};
	faceTints = {};
	playerLayers.clear();
	editor.playerLayers.clear();
	editor.surfaces.clear();
	editor.dragging.clear();
	editor.actor = {};
	Invalidate();
}

void Skin::PostPostLoad()
{
	stl::write_vfunc<0x6, Hooks::SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x7, Hooks::RestoreGeometry>(RE::VTABLE_BSLightingShader[0]);
}

std::shared_ptr<Skin::TextureEntry> Skin::RequestTexture(const std::string& a_path)
{
	if (a_path.empty())
		return {};
	auto& entry = textures[a_path];
	if (!entry)
		entry = std::make_shared<TextureEntry>();
	return entry;
}

SkinLibrary::Pointer Skin::FindMaterial(const std::string& a_key)
{
	if (a_key.empty())
		return std::make_shared<const SkinLibrary::Entry>();
	auto& entry = library[a_key];
	if (!entry)
		entry = std::make_shared<const SkinLibrary::Entry>(SkinLibrary::Read(a_key));
	return entry;
}

SkinMaterials::Material Skin::BaseMaterial(const std::string& a_key)
{
	if (editor.open && !a_key.empty() && a_key == editor.draftKey)
		return Apply({}, editor.material);
	const auto entry = FindMaterial(a_key);
	return entry->definition.status == Status::Valid ? entry->definition.material : SkinMaterials::Material{};
}

bool Skin::HasOverride(const std::string& a_key, const SkinCharacters::Customization* a_customization)
{
	if (a_key.empty())
		return false;
	// A hidden shared overlay on the normal map must not mask the diffuse material.
	bool inheritOverlays = true;
	if (a_customization) {
		if (const auto found = a_customization->materials.find(a_key); found != a_customization->materials.end()) {
			if (found->second.SelectsKey())
				return true;
			inheritOverlays = !found->second.overlays;
		}
	}
	if (editor.open && a_key == editor.draftKey)
		return editor.material.SelectsKey(inheritOverlays);
	const auto entry = FindMaterial(a_key);
	return entry->definition.status == Status::Valid && entry->definition.material.SelectsKey(inheritOverlays);
}

std::string Skin::ResolveActiveKey(const std::string& a_diffuseKey, const std::string& a_normalKey, const SkinCharacters::Customization* a_customization)
{
	if (!a_normalKey.empty() && HasOverride(a_normalKey, a_customization))
		return a_normalKey;
	if (!a_diffuseKey.empty() && HasOverride(a_diffuseKey, a_customization))
		return a_diffuseKey;
	return !a_diffuseKey.empty() ? a_diffuseKey : a_normalKey;
}

const SkinCharacters::Customization* Skin::EditorCustomization() const
{
	return editor.draftTarget ? &editor.character : nullptr;
}

const SkinCharacters::Customization* Skin::FindCustomization(const std::string& a_target, const SkinCharacters::State& a_state) const
{
	if (a_target.empty())
		return nullptr;
	if (editor.open && a_target == editor.draftTarget.key)
		return &editor.character;
	const auto* character = SkinCharacters::Find(a_state, a_target);
	return character ? &character->customization : nullptr;
}

SkinMaterials::Material Skin::Compose(const std::string& a_key, const SkinCharacters::Customization* a_customization, Layer a_upTo)
{
	auto material = BaseMaterial(a_key);
	if (!a_customization || a_upTo == Layer::Material)
		return material;
	material = Apply(material, ScalarsOnly(a_customization->all));
	if (a_upTo == Layer::CharacterMaterial)
		if (const auto found = a_customization->materials.find(a_key); found != a_customization->materials.end())
			material = Apply(material, found->second);
	return material;
}

Skin::GeometryEntry& Skin::Observe(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property)
{
	auto& entry = geometries[a_geometry];
	entry.frame = globals::state->frameCount;
	auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
	auto* actor = SkinSurfaces::Owner(a_geometry);
	const auto actorHandle = actor ? actor->GetHandle() : RE::ActorHandle{};
	if (!entry.geometry || entry.property.get() != a_property || entry.materialPointer != material ||
		entry.textureSet != material->textureSet.get() || entry.diffuse != material->diffuseTexture.get() ||
		entry.normal != material->normalTexture.get() || entry.actor != actorHandle || entry.parent != a_geometry->parent) {
		entry.geometry = RE::NiPointer(a_geometry);
		entry.property = RE::NiPointer(a_property);
		entry.materialPointer = material;
		entry.textureSet = material->textureSet.get();
		entry.diffuse = material->diffuseTexture.get();
		entry.normal = material->normalTexture.get();
		entry.parent = a_geometry->parent;
		entry.actor = actorHandle;
		entry.target = SkinCharacters::TargetOf(actor).key;
		const auto keys = SkinSurfaces::TextureKeys(a_property);
		entry.diffuseKey = keys.diffuse;
		entry.normalKey = keys.normal;
		entry.activeKey.clear();
		entry.overlays.reset();
		entry.previousPaint = {};
		entry.head = SkinSurfaces::IsHead(a_geometry);
		entry.thickness = SkinSurfaces::HasThickness(a_property);
		entry.ready = false;
	}
	return entry;
}

void Skin::Prepare(GeometryEntry& a_entry, const SkinCharacters::State& a_state)
{
	a_entry.diagnostic.clear();
	a_entry.textures = {};
	try {
		const auto* customization = FindCustomization(a_entry.target, a_state);
		const auto activeKey = ResolveActiveKey(a_entry.diffuseKey, a_entry.normalKey, customization);
		const bool sameKey = a_entry.activeKey == activeKey;
		a_entry.activeKey = activeKey;
		for (const auto& candidate : { a_entry.normalKey, a_entry.diffuseKey }) {
			if (candidate.empty())
				continue;
			const auto source = FindMaterial(candidate);
			if (source->definition.status == Status::Invalid)
				a_entry.diagnostic += source->path + ": " + source->definition.diagnostic + " ";
			if (candidate == a_entry.diffuseKey && a_entry.diffuseKey == a_entry.normalKey)
				break;
		}
		a_entry.effective = Resolve(Compose(a_entry.activeKey, customization, Layer::CharacterMaterial), settings.DefaultProfile);
		for (size_t i = 0; i < a_entry.textures.size(); ++i) {
			try {
				a_entry.textures[i] = RequestTexture(NormalizeTexturePath(a_entry.effective.textures[i]));
			} catch (const std::exception& error) {
				a_entry.diagnostic += std::string(TextureLabels()[i]) + ": " + error.what() + " ";
			}
		}
		for (size_t i = 0; i < 2; ++i)
			if (a_entry.textures[i] && a_entry.textures[i]->prepared && a_entry.textures[i]->resource.reconstructNormal)
				a_entry.diagnostic += T("feature.skin.bc5_unorm_is_only_supported_for_detail_normals_without_a", "BC5 UNORM is only supported for detail normals without a mask.");
		if (a_entry.effective.textures[2].empty())
			a_entry.textures[2] = RequestTexture(settings.DetailTexture);
		const bool editing = !a_entry.effective.overlays.empty() && editor.open && activeKey == editor.key && (MaterialDirty() || (!a_entry.target.empty() && a_entry.target == editor.draftTarget.key && CharacterDirty()));
		auto next = settings.EnableSkin ? overlayQueue.Request(a_entry.effective.overlays, editing) : nullptr;
		// Keep the last result while adjusting sliders on this surface, never across a layer or owner change.
		if (!editing || !sameKey || !next || !a_entry.overlays ||
			!std::ranges::equal(next->layers, a_entry.overlays->layers, {}, &Overlay::source, &Overlay::source))
			a_entry.previousPaint = {};
		else if (a_entry.overlays != next && a_entry.overlays->textures[0])
			a_entry.previousPaint = a_entry.overlays->textures;
		a_entry.overlays = std::move(next);
	} catch (const std::exception& e) {
		a_entry.overlays.reset();
		a_entry.previousPaint = {};
		a_entry.effective = Resolve({}, settings.DefaultProfile);
		a_entry.diagnostic = e.what();
	}
	a_entry.revision = revision;
	a_entry.characterRevision = a_state.revision;
	a_entry.ready = true;
}

void Skin::Prepass()
{
	std::lock_guard lock(mutex);
	const auto characters = SkinCharacters::Get();
	RestoreSampler();
	const bool open = EditorWindow::GetSingleton()->open;
	if (editor.open != open) {
		// Drafts preview only while the editor is open.
		editor.open = open;
		editor.editSharedOverlays = false;
		if (!open)
			editor.previewWetness = -1;
		Invalidate();
	}
	const auto frame = globals::state->frameCount;
	const auto* player = settings.EnableSkin ? FindCustomization("player", *characters) : nullptr;
	if (player && !player->playerLayers.empty() && !(globals::game::ui && globals::game::ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME))) {
		// Slot bindings and the player's native masks may change without a CS material edit.
		if (playerLayers != player->playerLayers || frame - lastTintRefresh >= 30) {
			playerLayers = player->playerLayers;
			lastTintRefresh = frame;
			auto* actor = RE::PlayerCharacter::GetSingleton();
			if (actor && actor->Get3D(false) && std::ranges::any_of(playerLayers, [](const auto& item) { return item.first.starts_with("Tint/"); }))
				faceTints.Update(*actor, playerLayers);
			else
				faceTints = {};
		}
	} else if (!playerLayers.empty()) {
		playerLayers.clear();
		faceTints = {};
	}
	if (!open)
		faceTints.gpu.reset();
	characterRevision = characters->revision;
	for (auto& [geometry, entry] : geometries) {
		if (entry.actor && !SkinSurfaces::Belongs(geometry, entry.actor.get().get())) {
			entry.overlays.reset();
			entry.previousPaint = {};
			entry.ready = false;
			continue;
		}
		if (!SkinMaterials::IsCompatible(entry.property.get())) {
			entry.overlays.reset();
			entry.previousPaint = {};
			entry.ready = false;
			continue;
		}
		if (!entry.ready || entry.revision != revision || entry.characterRevision != characters->revision)
			Prepare(entry, *characters);
	}
	for (auto& [path, entry] : textures) {
		if (!entry->prepared) {
			entry->resource = SkinTextures::Load(path);
			entry->prepared = true;
		}
	}
	overlayQueue.Update(editor.dragging);
	if (frame - lastPrune >= 120) {
		lastPrune = frame;
		std::erase_if(geometries, [frame, this](const auto& item) {
			return frame - item.second.frame > 600 &&
			       std::none_of(editor.surfaces.begin(), editor.surfaces.end(), [&](const auto& surface) { return surface.geometry.get() == item.first; });
		});
		std::erase_if(textures, [](const auto& item) { return item.second.use_count() == 1; });
	}
}

Skin::SkinData Skin::MakeData(const SkinMaterials::Material& a_material, bool a_head) const
{
	auto p = a_material.parameters;
	const auto fields = ParameterTable();
	for (size_t i = 0; i < fields.size(); ++i) {
		const auto& field = fields[i];
		auto& value = p.values[i];
		value = std::isfinite(value) ? std::clamp(value, field.minimum, field.maximum) : field.initial;
	}
	SkinData data{};
	data.skinParams = { p[Parameter::Roughness], p[Parameter::SecondaryRoughness], p[Parameter::SpecularTextureMultiplier], float(settings.EnableSkin) };
	data.skinParams2 = { p[Parameter::SecondarySpecularStrength], settings.ExtraSkinWetness, p[Parameter::Reflectance], p[Parameter::BaseColorMultiplier] };
	const float bodyTiling = a_head ? 1.0f : p[Parameter::BodyTilingMultiplier];
	data.skinDetailParams = { p[Parameter::DetailTiling] * bodyTiling, bodyTiling, p[Parameter::DetailStrength], float(p[Parameter::DetailEnabled] != 0) };
	data.sssParams = { p[Parameter::Transmission], p[Parameter::TransmissionDepth], p[Parameter::SSSAmount], p[Parameter::TransmissionEnabled] };
	data.fuzzParams = { p[Parameter::Fuzz], p[Parameter::FuzzRoughness], p[Parameter::FuzzF0], p[Parameter::ExtraEdgeRoughness] };
	data.physicalParams = { p[Parameter::PhysicalMainRoughnessMultiplier], p[Parameter::PhysicalSecondRoughnessMultiplier], p[Parameter::PhysicalSpecularStrength], p[Parameter::WetResponse] };
	data.wetParams = settings.WetParams;
	return data;
}

Skin::SkinData Skin::GetCommonBufferData()
{
	std::lock_guard lock(mutex);
	return MakeData(Resolve({}, settings.DefaultProfile), false);
}

void Skin::RestoreSampler()
{
	std::lock_guard lock(mutex);
	if (samplerBound) {
		auto* sampler = savedSampler.get();
		globals::d3d::context->PSSetSamplers(15, 1, &sampler);
		savedSampler = nullptr;
		samplerBound = false;
	}
}

void Skin::BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass)
{
	std::lock_guard lock(mutex);
	RestoreSampler();
	pendingViews = {};
	pendingOverlays = {};
	texturesDirty = true;
	if (!PerGeometryCB)
		return;
	PerGeometryData data{};
	data.profile = MakeData(Resolve({}, settings.DefaultProfile), false);
	data.profile.skinParams.w = 0;
	if (a_pass && SkinSurfaces::IsRaceMenuOverlay(a_pass->geometry, a_pass->shaderProperty)) {
		// Modify the existing draw only. Never send the overlay geometry through the skin paint stack.
		if (!playerLayers.empty() && SkinSurfaces::Belongs(a_pass->geometry, RE::PlayerCharacter::GetSingleton())) {
			const auto found = playerLayers.find(a_pass->geometry->name.c_str());
			const auto alpha = static_cast<RE::BSLightingShaderMaterialBase*>(a_pass->shaderProperty->material)->materialAlpha;
			if (found != playerLayers.end() && std::isfinite(alpha) && alpha > 0 && found->second.source == SkinSurfaces::DiffuseKey(a_pass->shaderProperty)) {
				const auto& layer = found->second;
				data.profile.skinParams.w = 1;
				data.profile.skinParams2.w = 1;
				data.profile.skinDetailParams.w = 0;
				data.playerLayer = 1;
				data.layerSurface[0] = layer.roughness;
				data.layerSurface[1] = layer.metallic;
				data.layerTint = { layer.color[0], layer.color[1], layer.color[2], layer.opacity };
			}
		}
	} else if (a_pass && a_pass->geometry && a_pass->shaderProperty) {
		// GetWetness walks the parent chain to find the actor; skip statics, which are never skinned.
		if (a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned))
			data.skinPerGeometry = GetWetness(a_pass->geometry);
		if (SkinMaterials::IsCompatible(a_pass->shaderProperty)) {
			auto& entry = Observe(a_pass->geometry, a_pass->shaderProperty);
			data.profile = MakeData(Resolve({}, settings.DefaultProfile), entry.head);
			data.profile.skinDetailParams.w = 0;
			if (entry.ready && entry.revision == revision && entry.characterRevision == characterRevision) {
				data.profile = MakeData(entry.effective, entry.head);
				if (entry.head && entry.target == "player" && faceTints.views[2] &&
					entry.materialPointer->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGen)
					data.playerLayer = faceTints.recolored ? 3 : 2;
				if (entry.overlays) {
					const auto& result = *entry.overlays;
					if (result.textures[0] || !result.diagnostic.empty())
						entry.previousPaint = {};
					const auto& pair = result.textures[0] ? result.textures : entry.previousPaint;
					if (result.live[0])
						pendingOverlays = result.live;
					else
						for (size_t i = 0; i < pair.size(); ++i)
							if (pair[i] && pair[i]->rendererTexture)
								pendingOverlays[i].copy_from(REX::W32::AsReal(pair[i]->rendererTexture->resourceView));
					data.hasOverlays = pendingOverlays[0] && pendingOverlays[1];
					if (!data.hasOverlays)
						pendingOverlays = {};
				}
				for (size_t i = 0; i < entry.textures.size(); ++i) {
					if (entry.textures[i] && (i == 2 || !entry.textures[i]->resource.reconstructNormal))
						pendingViews[i] = entry.textures[i]->resource.view;
				}
				data.materialFlags = { float(bool(pendingViews[0])), float(bool(pendingViews[1])),
					float(entry.textures[2] && entry.textures[2]->resource.reconstructNormal), float(entry.thickness) };
				if (!pendingViews[2])
					data.profile.skinDetailParams.w = 0;
				if (editor.open && editor.previewWetness >= 0 &&
					((!editor.draftKey.empty() && (entry.activeKey == editor.draftKey || entry.diffuseKey == editor.draftKey || entry.normalKey == editor.draftKey)) ||
						(!entry.target.empty() && entry.target == editor.draftTarget.key)))
					data.skinPerGeometry = { editor.previewWetness, 0, 0, 0 };
			}
		}
	}
	if (!perGeometryUploaded || std::memcmp(&data, &uploadedPerGeometryData, sizeof(data)) != 0) {
		PerGeometryCB->Update(data);
		uploadedPerGeometryData = data;
		perGeometryUploaded = true;
	}
	ID3D11Buffer* buffer = PerGeometryCB->CB();
	globals::d3d::context->PSSetConstantBuffers(7, 1, &buffer);
}

void Skin::SetShaderResources(ID3D11DeviceContext* a_context)
{
	std::lock_guard lock(mutex);
	if (!texturesDirty)
		return;
	constexpr std::array<UINT, 3> slots{ 71, 74, 72 };
	for (size_t i = 0; i < slots.size(); ++i) {
		auto* view = pendingViews[i].get();
		a_context->PSSetShaderResources(slots[i], 1, &view);
	}
	if (pendingOverlays[0] || overlaysBound) {
		ID3D11ShaderResourceView* pair[] = { pendingOverlays[0].get(), pendingOverlays[1].get() };
		a_context->PSSetShaderResources(38, 2, pair);
		overlaysBound = pair[0] != nullptr;
		pendingOverlays = {};
	}
	const bool bindTints = uploadedPerGeometryData.playerLayer >= 2;
	if (bindTints || tintsBound) {
		ID3D11ShaderResourceView* views[3]{};
		if (bindTints)
			for (size_t i = 0; i < faceTints.views.size(); ++i)
				views[i] = faceTints.views[i].get();
		a_context->PSSetShaderResources(42, 3, views);
		tintsBound = bindTints;
	}
	if (pendingViews[2] && detailSampler) {
		a_context->PSGetSamplers(15, 1, savedSampler.put());
		auto* sampler = detailSampler.get();
		a_context->PSSetSamplers(15, 1, &sampler);
		samplerBound = true;
	}
	texturesDirty = false;
}

void Skin::Hooks::SetupGeometry::thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_flags)
{
	globals::features::skin.BSLightingShader_SetupGeometry(a_pass);
	func(a_shader, a_pass, a_flags);
}

void Skin::Hooks::RestoreGeometry::thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_flags)
{
	globals::features::skin.RestoreSampler();
	func(a_shader, a_pass, a_flags);
}
