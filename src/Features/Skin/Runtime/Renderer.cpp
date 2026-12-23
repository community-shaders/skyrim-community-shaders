#include "Features/Skin.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Simulation/Publication.h"
#include "Snapshot/Holders.h"

#include "CSEditor/EditorWindow.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/NativeHooks.h"
#include "Utils/ThreadSide.h"

#include <cmath>

using namespace SkinMaterials;

void Skin::Invalidate(bool a_resources)
{
	++revision;
	if (a_resources) {
		textures.clear();
		library.clear();
		for (auto& [geometry, entry] : geometries)
			entry.textures = {};
	}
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

void Skin::SetupResources()
{
	std::lock_guard lock(mutex);
	RestoreSampler();
	detailSampler = nullptr;
	PerGeometryCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<PerGeometryData>(), "Skin::PerGeometryCB");
	perGeometryUploaded = false;
	const auto sampler = DetailSamplerDesc();
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&sampler, detailSampler.put()));
	Util::SetResourceName(detailSampler.get(), "Skin::DetailSampler");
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
	editor.surfaces.clear();
	editor.actor = {};
	Invalidate();
}

void Skin::PostPostLoad()
{
	stl::write_vfunc<0x6, Hooks::SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x7, Hooks::RestoreGeometry>(RE::VTABLE_BSLightingShader[0]);
	NativeHooks::ReplacedBy<Hooks::SetupGeometry, Hooks::RestoreGeometry>("the skin records (Integrations/AdvancedSkin)");
	Snapshot::RegisterCapture(&Skin::Capture);
}

void Skin::Capture(Snapshot::Builder& a_builder)
{
	auto& skin = globals::features::skin;
	if (!skin.loaded)
		return;
	std::lock_guard lock(skin.mutex);
	skin.CaptureWetness(a_builder);
	// Graph modes: the owners are checked and the old entries pruned on the game side, once per update, since the engine's jobs change the
	// scene graph beside the render. Plain D3D11 does both at Prepass.
	if (RenderGraph::Engine::DrivesFrame()) {
		skin.RevalidateOwners(&a_builder.Built());
		skin.PruneGeometries();
	}
}

bool Skin::RegisterHolders()
{
	Snapshot::Holders::Register({ .name = "Skin.Geometries", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Any,
		.count = [] {
			auto* skin = GetSingleton();
			const std::scoped_lock lock(skin->mutex);
			return Snapshot::Holders::Count{ .items = skin->geometries.size() };
		},
		.holds = "a skin surface Skin resolved a material for: its geometry and property references",
		.end = &Skin::LeaveWorld, .order = Snapshot::Holders::EndOrder::Skin });
	return true;
}

void Skin::LeaveWorld()
{
	auto* skin = GetSingleton();
	const std::scoped_lock lock(skin->mutex);
	std::erase_if(skin->geometries, [skin](const auto& item) {
		return std::none_of(skin->editor.surfaces.begin(), skin->editor.surfaces.end(), [&](const auto& surface) { return surface.geometry.get() == item.first; });
	});
}

namespace
{
	[[maybe_unused]] const bool g_skinHolders = Skin::RegisterHolders();
}

void Skin::PruneGeometries()
{
	// Entries hold references on engine geometry, so the last release runs engine destructors: game side in the graph modes.
	ThreadSide::ExpectGame("Advanced Skin's geometry entries release");
	const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
	if (frame - lastPrune < 120)
		return;
	lastPrune = frame;
	std::erase_if(geometries, [frame, this](const auto& item) {
		return frame - item.second.frame > 600 &&
		       std::none_of(editor.surfaces.begin(), editor.surfaces.end(), [&](const auto& surface) { return surface.geometry.get() == item.first; });
	});
}

void Skin::RevalidateOwners(const Snapshot::FrameSnapshot* a_snapshot)
{
	using SceneRenderer::WriterPublish::ActorReader;
	using SceneRenderer::WriterPublish::ReaderCheck;
	std::lock_guard lock(mutex);
	// A recorded geometry's owner and compatibility come from its surface record. One without a record is asked itself: its actor hasn't
	// published since the geometry was keyed, or DCLF draws nothing of it.
	const auto* records = a_snapshot ? SceneRenderer::WriterPublish::ReadActors(a_snapshot->sim.get()) : nullptr;
	std::uint64_t fromRecord = 0, noRecord = 0;
	for (auto& [geometry, entry] : geometries) {
		const auto* published = records ? records->Find(geometry) : nullptr;
		if (const auto* surface = published ? static_cast<const SurfaceInputs*>(published->surface.get()) : nullptr) {
			entry.stale = (entry.actor && surface->owner != entry.actor) || !surface->compatible;
			++fromRecord;
			continue;
		}
		++noRecord;
		entry.stale = IsStale(geometry, entry);
	}
	SceneRenderer::WriterPublish::NoteReader(ActorReader::SkinOwners, ReaderCheck::FromRecord, fromRecord);
	SceneRenderer::WriterPublish::NoteReader(ActorReader::SkinOwners, ReaderCheck::NoRecord, noRecord);
}

bool Skin::IsStale(RE::BSGeometry* a_geometry, const GeometryEntry& a_entry)
{
	// An entry observed from a surface record holds no property: its record's compatibility stands until the next observe.
	const bool compatible = a_entry.property ? SkinMaterials::IsCompatible(a_entry.property.get()) : a_entry.compatible;
	return (a_entry.actor && !SkinSurfaces::Belongs(a_geometry, a_entry.actor.get().get())) || !compatible;
}

bool Skin::SurfaceInputs::SameKeys(const SurfaceInputs& a_other) const
{
	return property == a_other.property && material == a_other.material && textureSet == a_other.textureSet && diffuse == a_other.diffuse &&
	       normal == a_other.normal && parent == a_other.parent && alpha == a_other.alpha && flags == a_other.flags && blending == a_other.blending &&
	       compatible == a_other.compatible && owner == a_other.owner;
}

void Skin::ReadSurfaceKeys(RE::BSGeometry* a_geometry, SurfaceInputs& a_out)
{
	a_out = {};
	if (!a_geometry)
		return;
	const auto& data = a_geometry->GetGeometryRuntimeData();
	auto* property = data.shaderProperty.get();
	a_out.parent = a_geometry->parent;
	a_out.property = property;
	if (const auto* alpha = data.alphaProperty.get()) {
		a_out.alpha = alpha;
		a_out.blending = alpha->GetAlphaBlending();
	}
	if (!property)
		return;
	a_out.flags = property->flags.underlying();
	a_out.material = property->material;
	a_out.compatible = SkinMaterials::IsCompatible(property);
	if (!a_out.compatible)
		return;
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
	a_out.textureSet = material->textureSet.get();
	a_out.diffuse = material->diffuseTexture.get();
	a_out.normal = material->normalTexture.get();
	if (auto* owner = SkinSurfaces::Owner(a_geometry))
		a_out.owner = owner->GetHandle();
}

Skin::SurfaceInputs Skin::ReadSurface(RE::BSGeometry* a_geometry)
{
	SurfaceInputs inputs;
	ReadSurfaceKeys(a_geometry, inputs);
	if (!inputs.compatible)
		return inputs;
	auto* property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
	inputs.overlay = SkinSurfaces::IsRaceMenuOverlay(a_geometry, property);
	inputs.head = SkinSurfaces::IsHead(a_geometry);
	inputs.thickness = SkinSurfaces::HasThickness(property);
	auto keys = SkinSurfaces::TextureKeys(property);
	inputs.diffuseKey = std::move(keys.diffuse);
	inputs.normalKey = std::move(keys.normal);
	// The owner again, not through its handle: a handle lookup holds a reference, which may not be let go on a job thread.
	if (auto* owner = SkinSurfaces::Owner(a_geometry))
		inputs.target = SkinCharacters::TargetOf(owner).key;
	return inputs;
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

bool Skin::HasMaterialOverride(const std::string& a_key)
{
	if (a_key.empty())
		return false;
	if (editor.open && a_key == editor.draftKey)
		return !editor.material.Empty();
	const auto entry = FindMaterial(a_key);
	return entry->definition.status == Status::Valid && !entry->definition.material.Empty();
}

bool Skin::HasOverride(const std::string& a_key, const SkinCharacters::Customization* a_customization)
{
	if (HasMaterialOverride(a_key))
		return true;
	if (!a_customization || a_key.empty())
		return false;
	const auto found = a_customization->materials.find(a_key);
	return found != a_customization->materials.end() && !found->second.Empty();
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

Skin::GeometryEntry& Skin::Observe(RE::BSGeometry* a_geometry, const SurfaceInputs& a_inputs)
{
	auto& entry = geometries[a_geometry];
	entry.frame = globals::state->frameCount;
	// The same test as the live Observe, on the record's keys. The record holds no property, so the entry holds none either.
	if (!entry.geometry || entry.propertyKey != a_inputs.property || entry.materialPointer != a_inputs.material || entry.textureSet != a_inputs.textureSet ||
		entry.diffuse != a_inputs.diffuse || entry.normal != a_inputs.normal || entry.actor != a_inputs.owner || entry.parent != a_inputs.parent) {
		entry.geometry = RE::NiPointer(a_geometry);
		entry.property = nullptr;
		entry.propertyKey = a_inputs.property;
		entry.compatible = a_inputs.compatible;
		entry.materialPointer = static_cast<const RE::BSShaderMaterial*>(a_inputs.material);
		entry.textureSet = static_cast<const RE::BSTextureSet*>(a_inputs.textureSet);
		entry.diffuse = static_cast<const RE::NiSourceTexture*>(a_inputs.diffuse);
		entry.normal = static_cast<const RE::NiSourceTexture*>(a_inputs.normal);
		entry.parent = static_cast<RE::NiAVObject*>(const_cast<void*>(a_inputs.parent));
		entry.actor = a_inputs.owner;
		entry.target = a_inputs.target;
		entry.diffuseKey = a_inputs.diffuseKey;
		entry.normalKey = a_inputs.normalKey;
		entry.activeKey.clear();
		entry.head = a_inputs.head;
		entry.thickness = a_inputs.thickness;
		entry.ready = false;
		entry.stale = false;
	}
	return entry;
}

Skin::GeometryEntry& Skin::Observe(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property)
{
	auto& entry = geometries[a_geometry];
	entry.frame = globals::state->frameCount;
	auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
	auto* actor = SkinSurfaces::Owner(a_geometry);
	const auto actorHandle = actor ? actor->GetHandle() : RE::ActorHandle{};
	if (!entry.geometry || entry.propertyKey != a_property || entry.materialPointer != material ||
		entry.textureSet != material->textureSet.get() || entry.diffuse != material->diffuseTexture.get() ||
		entry.normal != material->normalTexture.get() || entry.actor != actorHandle || entry.parent != a_geometry->parent) {
		entry.geometry = RE::NiPointer(a_geometry);
		entry.property = RE::NiPointer(a_property);
		entry.propertyKey = a_property;
		entry.compatible = true;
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
		entry.head = SkinSurfaces::IsHead(a_geometry);
		entry.thickness = SkinSurfaces::HasThickness(a_property);
		entry.ready = false;
		entry.stale = false;
	}
	return entry;
}

void Skin::Prepare(GeometryEntry& a_entry, const SkinCharacters::State& a_state)
{
	a_entry.diagnostic.clear();
	a_entry.textures = {};
	try {
		const auto* customization = FindCustomization(a_entry.target, a_state);
		a_entry.activeKey = ResolveActiveKey(a_entry.diffuseKey, a_entry.normalKey, customization);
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
	} catch (const std::exception& e) {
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
		if (!open)
			editor.previewWetness = -1;
		Invalidate();
	}
	characterRevision = characters->revision;
	const bool atCapture = RenderGraph::Engine::DrivesFrame();
	for (auto& [geometry, entry] : geometries) {
		// The graph modes took the owners at the capture (RevalidateOwners).
		if (!atCapture)
			entry.stale = IsStale(geometry, entry);
		if (entry.stale) {
			preparedRevision += entry.ready;
			entry.ready = false;
			continue;
		}
		if (!entry.ready || entry.revision != revision || entry.characterRevision != characters->revision) {
			Prepare(entry, *characters);
			++preparedRevision;
		}
	}
	for (auto& [path, entry] : textures) {
		if (!entry->prepared) {
			entry->resource = SkinTextures::Load(path);
			entry->prepared = true;
			++preparedRevision;
		}
	}
	if (!atCapture)
		PruneGeometries();
	const auto frame = globals::state->frameCount;
	if (frame - lastTexturePrune >= 120) {
		lastTexturePrune = frame;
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
	data.skinParams = float4{ p[Parameter::Roughness], p[Parameter::SecondaryRoughness], p[Parameter::SpecularTextureMultiplier], float(settings.EnableSkin) };
	data.skinParams2 = float4{ p[Parameter::SecondarySpecularStrength], settings.ExtraSkinWetness, p[Parameter::Reflectance], p[Parameter::BaseColorMultiplier] };
	const float bodyTiling = a_head ? 1.0f : p[Parameter::BodyTilingMultiplier];
	data.skinDetailParams = float4{ p[Parameter::DetailTiling] * bodyTiling, bodyTiling, p[Parameter::DetailStrength], float(p[Parameter::DetailEnabled] != 0) };
	data.sssParams = float4{ p[Parameter::Transmission], p[Parameter::TransmissionDepth], p[Parameter::SSSAmount], p[Parameter::TransmissionEnabled] };
	data.fuzzParams = float4{ p[Parameter::Fuzz], p[Parameter::FuzzRoughness], p[Parameter::FuzzF0], p[Parameter::ExtraEdgeRoughness] };
	data.physicalParams = float4{ p[Parameter::PhysicalMainRoughnessMultiplier], p[Parameter::PhysicalSecondRoughnessMultiplier], p[Parameter::PhysicalSpecularStrength], p[Parameter::WetResponse] };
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

Skin::GeometryMaterial Skin::ResolveGeometryMaterial(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property)
{
	std::lock_guard lock(mutex);
	GeometryMaterial result;
	result.profile = MakeData(Resolve({}, settings.DefaultProfile), false);
	result.profile.skinParams.w = 0;
	if (!a_geometry || SkinSurfaces::IsRaceMenuOverlay(a_geometry, a_property) || !SkinMaterials::IsCompatible(a_property))
		return result;
	return MaterialOf(Observe(a_geometry, a_property), std::move(result));
}

Skin::GeometryMaterial Skin::ResolveGeometryMaterial(RE::BSGeometry* a_geometry, const SurfaceInputs& a_inputs)
{
	std::lock_guard lock(mutex);
	GeometryMaterial result;
	result.profile = MakeData(Resolve({}, settings.DefaultProfile), false);
	result.profile.skinParams.w = 0;
	if (!a_geometry || a_inputs.overlay || !a_inputs.compatible)
		return result;
	return MaterialOf(Observe(a_geometry, a_inputs), std::move(result));
}

Skin::GeometryMaterial Skin::MaterialOf(GeometryEntry& entry, GeometryMaterial result)
{
	result.profile = MakeData(Resolve({}, settings.DefaultProfile), entry.head);
	result.profile.skinDetailParams.w = 0;
	if (!entry.ready || entry.revision != revision || entry.characterRevision != characterRevision)
		return result;
	result.profile = MakeData(entry.effective, entry.head);
	for (size_t i = 0; i < result.views.size(); ++i) {
		if (entry.textures[i] && (i == 2 || !entry.textures[i]->resource.reconstructNormal))
			result.views[i] = entry.textures[i]->resource.view;
	}
	result.materialFlags = float4{ float(bool(result.views[0])), float(bool(result.views[1])),
		float(entry.textures[2] && entry.textures[2]->resource.reconstructNormal), float(entry.thickness) };
	if (!result.views[2])
		result.profile.skinDetailParams.w = 0;
	if (editor.open && editor.previewWetness >= 0 &&
		((!editor.draftKey.empty() && (entry.activeKey == editor.draftKey || entry.diffuseKey == editor.draftKey || entry.normalKey == editor.draftKey)) ||
			(!entry.target.empty() && entry.target == editor.draftTarget.key)))
		result.previewWetness = editor.previewWetness;
	return result;
}

uint64_t Skin::MaterialRevision()
{
	std::lock_guard lock(mutex);
	MaterialInputs inputs{ revision, characterRevision, preparedRevision, settings.EnableSkin, settings.DefaultProfile, settings.ExtraSkinWetness, settings.WetParams,
		editor.open, editor.previewWetness, editor.draftKey, editor.draftTarget.key };
	if (inputs != materialInputs) {
		materialInputs = std::move(inputs);
		++materialRevision;
	}
	return materialRevision;
}

void Skin::BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass)
{
	std::lock_guard lock(mutex);
	RestoreSampler();
	pendingViews = {};
	texturesDirty = true;
	if (!PerGeometryCB)
		return;
	auto* geometry = a_pass ? a_pass->geometry : nullptr;
	auto* property = a_pass ? a_pass->shaderProperty : nullptr;
	PerGeometryData data{};
	// GetWetness walks the parent chain to find the actor; skip statics, which are never skinned.
	if (geometry && property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned) && !SkinSurfaces::IsRaceMenuOverlay(geometry, property))
		data.skinPerGeometry = GetWetness(geometry);
	auto material = ResolveGeometryMaterial(geometry, property);
	data.materialFlags = material.materialFlags;
	data.profile = material.profile;
	if (material.previewWetness)
		data.skinPerGeometry = float4{ *material.previewWetness, 0, 0, 0 };
	pendingViews = std::move(material.views);
	lastGeometryData = data;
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
