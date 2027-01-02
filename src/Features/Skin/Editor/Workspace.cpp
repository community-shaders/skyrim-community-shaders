#include "Features/Skin.h"
#include "Snapshot/EngineReads.h"

#include "CSEditor/EditorWindow.h"
#include "Globals.h"
#include "State.h"
#include "Utils/GameThread.h"
#include "Utils/UI.h"

#include <set>
#include <utility>

// Editor state and actions: selection, drafts, saving and history. Drawing lives in Layout.cpp and Editor.cpp.

using namespace SkinMaterials;
using namespace SkinEditor;

namespace
{
	Changes ToChanges(const SkinMaterials::Material& a_material)
	{
		Changes result;
		if (!a_material.enabled)
			return result;
		for (size_t i = 0; i < ParameterCount; ++i)
			if (a_material.specified[i])
				result.parameters[i] = a_material.parameters.values[i];
		for (size_t i = 0; i < TextureCount; ++i)
			if (!a_material.textures[i].empty())
				result.textures[i] = { TextureMode::Resource, a_material.textures[i] };
		return result;
	}
}

void Skin::RunJob(std::function<EditorResult()> a_work, bool a_save, EditorResult a_failed)
{
	auto job = [work = std::move(a_work), failed = std::move(a_failed)] {
		EditorResult result;
		try {
			result = work();
		} catch (const std::exception& error) {
			result = [message = std::string(error.what()), failed](Skin& a_skin) {
				a_skin.Notify(message, true);
				if (failed)
					failed(a_skin);
			};
		}
		EditorResults().Push(std::move(result));
	};
	if (a_save)
		SkinFiles::Lane().PostSave(std::move(job));
	else
		SkinFiles::Lane().Post(std::move(job));
}

RenderGraph::Frame::EventQueue<Skin::EditorResult, 64>& Skin::EditorResults()
{
	static auto* results = new RenderGraph::Frame::EventQueue<EditorResult, 64>;
	return *results;
}

void Skin::TakeEditorResults()
{
	if (const auto ended = worldsEnded.load(std::memory_order_acquire); std::exchange(editor.worldsEnded, ended) != ended) {
		editor.surfaces.clear();
		editor.actor = {};
		editor.refreshing = false;
	}
	EditorResults().Drain([this](EditorResult&& a_result) {
		try {
			if (a_result)
				a_result(*this);
		} catch (const std::exception& error) {
			Notify(error.what(), true);
		}
	});
}

bool Skin::MaterialDirty() const
{
	return !editor.draftKey.empty() && editor.material != editor.materialBaseline;
}

bool Skin::CharacterDirty() const
{
	return editor.draftTarget && editor.character != editor.characterBaseline;
}

bool Skin::LayerDirty(Layer a_layer) const
{
	switch (a_layer) {
	case Layer::Material:
		return MaterialDirty();
	case Layer::CharacterAll:
		return CharacterDirty() && editor.character.all != editor.characterBaseline.all;
	default:
		{
			if (!CharacterDirty())
				return false;
			const auto current = editor.character.materials.find(editor.key);
			const auto saved = editor.characterBaseline.materials.find(editor.key);
			const auto empty = Changes{};
			return (current == editor.character.materials.end() ? empty : current->second) !=
			       (saved == editor.characterBaseline.materials.end() ? empty : saved->second);
		}
	}
}

bool Skin::LayerAvailable(Layer a_layer) const
{
	return a_layer == Layer::Material ? !editor.key.empty() && editor.draftKey == editor.key : bool(editor.draftTarget) && (a_layer == Layer::CharacterAll || !editor.key.empty());
}

const char* Skin::LayerLabel(Layer a_layer) const
{
	switch (a_layer) {
	case Layer::Material:
		return T("feature.skin.layer_material", "Texture material");
	case Layer::CharacterAll:
		return T("feature.skin.layer_character_all", "Whole character");
	default:
		return T("feature.skin.layer_character_material", "Character on this texture");
	}
}

void Skin::Notify(const std::string& a_message, bool a_error) const
{
	if (auto* window = EditorWindow::GetSingleton())
		window->ShowNotification(a_message, a_error ? Util::Colors::GetError() : Util::Colors::GetSuccess(),
			a_error ? EditorWindow::kLongNotificationDuration : Util::Notifications::kDefaultDuration);
	if (a_error)
		logger::warn("[Advanced Skin Editor] {}", a_message);
}

void Skin::ChangeEditor(bool a_discards, std::function<void()> a_action)
{
	if (a_discards && !editor.discardConfirmed)
		editor.pendingAction = std::move(a_action);
	else
		a_action();
}

void Skin::ReadActor(std::function<RE::NiPointer<RE::Actor>()> a_find, std::function<void(Skin&, const Editor::Shown&)> a_take)
{
	GameThread::Queue("Advanced Skin: the editor's read of its actor", [this, find = std::move(a_find), take = std::move(a_take)] {
		EditorResult result;
		try {
			result = [ended = worldsEnded.load(std::memory_order_acquire), shown = ShownBy(find().get()), take](Skin& a_skin) {
				if (a_skin.worldsEnded.load(std::memory_order_acquire) == ended)
					take(a_skin, shown);
			};
		} catch (const std::exception& error) {
			result = [message = std::string(error.what())](Skin& a_skin) {
				a_skin.editor.refreshing = false;
				a_skin.Notify(message, true);
			};
		}
		EditorResults().Push(std::move(result));
	});
}

void Skin::SelectActor(Editor::Source a_source)
{
	const auto find = [a_source] {
		RE::NiPointer<RE::Actor> actor;
		if (a_source == Editor::Source::Player) {
			actor.reset(CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()));
		} else {
			const auto reference = RE::Console::GetSelectedRef();
			actor.reset(reference ? reference->As<RE::Actor>() : nullptr);
			if (!actor)
				throw std::runtime_error(T("feature.skin.select_a_reference_in_the_console_or_choose_player", "Select a reference in the console, or choose Player."));
		}
		if (!actor || !actor->Get3D(false))
			throw std::runtime_error(T("feature.skin.select_loaded_character", "Select a character with loaded 3D."));
		return actor;
	};
	ReadActor(find, [a_source](Skin& a_skin, const Editor::Shown& a_shown) { a_skin.ShowActor(a_shown, a_source); });
}

void Skin::ShowActor(const Editor::Shown& a_shown, Editor::Source a_source)
{
	ChangeEditor(CharacterDirty() && !(a_shown.target == editor.draftTarget), [this, a_shown, a_source] {
		editor.source = a_source;
		editor.actor = a_shown.actor;
		editor.actorName = a_shown.name;
		const auto& target = a_shown.target;
		if (!(target == editor.draftTarget) || !editor.draftTarget) {
			editor.draftTarget = target;
			++editor.characterDraft;
			// Held, since a save on the file lane publishes new ones.
			const auto characters = SkinCharacters::Get();
			const auto* saved = target ? SkinCharacters::Find(*characters, target.key) : nullptr;
			editor.character = editor.characterBaseline = saved ? saved->customization : SkinCharacters::Customization{};
			if (!saved)
				editor.character.name = editor.characterBaseline.name = editor.actorName;
			editor.undo.clear();
			editor.redo.clear();
		}
		if (!LayerAvailable(editor.layer))
			editor.layer = Layer::Material;
		editor.surfaces = a_shown.surfaces;
		editor.lastRefresh = globals::state->frameCount;
		const bool shown = std::any_of(editor.surfaces.begin(), editor.surfaces.end(), [this](const auto& surface) {
			return surface.diffuseKey == editor.key || surface.normalKey == editor.key;
		});
		if (!shown && !MaterialDirty()) {
			// Prefer the body: it is usually what an author is working on and what armor shares.
			const auto hasAnyKey = [](const Editor::Surface& surface) { return !surface.diffuseKey.empty() || !surface.normalKey.empty(); };
			const auto body = std::find_if(editor.surfaces.begin(), editor.surfaces.end(), [&](const auto& surface) {
				return hasAnyKey(surface) && surface.description.part == SkinSurfaces::Part::Body;
			});
			const auto any = std::find_if(editor.surfaces.begin(), editor.surfaces.end(), hasAnyKey);
			const auto chosen = body != editor.surfaces.end() ? body : any;
			if (chosen != editor.surfaces.end()) {
				// Asking posts the reads of both material files. Jobs run in order, so the result below runs once both are read.
				(void)EditorMaterials().ActiveKey(chosen->diffuseKey, chosen->normalKey, EditorCustomization());
				RunJob([handle = editor.actor, before = editor.key, diffuse = chosen->diffuseKey, normal = chosen->normalKey]() -> EditorResult {
					return [handle, before, diffuse, normal](Skin& a_skin) {
						auto& editor = a_skin.editor;
						// Something else was selected meanwhile.
						if (editor.actor != handle || editor.key != before || a_skin.MaterialDirty())
							return;
						editor.key = a_skin.EditorMaterials().ActiveKey(diffuse, normal, a_skin.EditorCustomization());
						a_skin.LoadMaterialDraft(editor.key);
					};
				});
			}
		}
		Invalidate();
	});
}

void Skin::RefreshSurfaces()
{
	editor.lastRefresh = globals::state->frameCount;
	editor.refreshing = true;
	ReadActor([handle = editor.actor] { return handle.get(); },
		[handle = editor.actor](Skin& a_skin, const Editor::Shown& a_shown) {
			auto& editor = a_skin.editor;
			editor.refreshing = false;
			if (editor.actor != handle)
				return;
			editor.surfaces = a_shown.surfaces;
			// Null once the actor is gone.
			editor.actor = a_shown.actor;
		});
}

Skin::Editor::Shown Skin::ShownBy(RE::Actor* a_actor)
{
	Editor::Shown shown;
	if (!a_actor)
		return shown;
	shown.actor = a_actor->GetHandle();
	shown.name = a_actor->GetName() ? a_actor->GetName() : "";
	shown.target = SkinCharacters::TargetOf(a_actor);
	auto& surfaces = shown.surfaces;
	std::set<RE::NiAVObject*> roots;
	for (bool first : { false, true }) {
		if (first && a_actor != CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()))
			continue;
		auto* root = a_actor->Get3D(first);
		if (!root || !roots.insert(root).second)
			continue;
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geometry) {
			auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
			if (IsCompatible(property) && !SkinSurfaces::IsRaceMenuOverlay(geometry, property)) {
				auto keys = SkinSurfaces::TextureKeys(property);
				surfaces.push_back({ std::move(keys.diffuse), std::move(keys.normal), SkinSurfaces::Describe(geometry, a_actor) });
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}
	std::stable_sort(surfaces.begin(), surfaces.end(), [](const auto& a, const auto& b) {
		return std::tie(a.description.firstPerson, a.description.part) < std::tie(b.description.firstPerson, b.description.part);
	});
	return shown;
}

void Skin::SelectKey(const std::string& a_key)
{
	if (a_key.empty() || a_key == editor.key)
		return;
	ChangeEditor(MaterialDirty(), [this, a_key] {
		editor.key = a_key;
		// The unsaved changes were discarded. The old draft stays selected until the new one is read.
		editor.material = editor.materialBaseline;
		LoadMaterialDraft(a_key);
		if (!LayerAvailable(editor.layer))
			editor.layer = Layer::Material;
	});
}

void Skin::LoadMaterialDraft(const std::string& a_key, bool a_clearHistory)
{
	const auto request = ++editor.draftRequest;
	// Now, not once the file is read: the character can be edited until then, and those edits stay undoable.
	if (a_clearHistory) {
		editor.undo.clear();
		editor.redo.clear();
	}
	RunJob([request, key = a_key]() -> EditorResult {
		const auto entry = SkinLibrary::Read(key);
		std::string warning;
		if (entry.definition.authoredFor) {
			try {
				if (ResourceFingerprint(key) != *entry.definition.authoredFor)
					warning = T("feature.skin.material_authored_for_other_texture", "This material was made for a different version of this texture. Its painted masks may not line up; check the result or save again to accept it.");
			} catch (const std::exception& e) {
				warning = e.what();
			}
		}
		return [request, key, definition = entry.definition, warning](Skin& a_skin) {
			auto& editor = a_skin.editor;
			// Another texture was selected meanwhile, or this one's draft was edited.
			if (request != editor.draftRequest || (key == editor.draftKey && a_skin.MaterialDirty()))
				return;
			editor.draftKey = key;
			editor.material = editor.materialBaseline = definition.status == Status::Valid ? ToChanges(definition.material) : Changes{};
			editor.recordFingerprint = definition.status != Status::Valid || definition.authoredFor.has_value();
			editor.fingerprintWarning = warning;
			// Keep character undo/redo, but never restore the material from before the load.
			for (auto& draft : editor.undo)
				draft.material = editor.material;
			for (auto& draft : editor.redo)
				draft.material = editor.material;
			editor.thumbnailKey.clear();
			a_skin.Invalidate();
		};
	});
}

std::filesystem::path Skin::OutputRoot() const
{
	return settings.MaterialOutputFolder.empty() ? std::filesystem::path("Data") : std::filesystem::u8path(settings.MaterialOutputFolder);
}

void Skin::SaveMaterial(const std::filesystem::path& a_root)
{
	if (editor.draftKey.empty())
		throw std::runtime_error(T("feature.skin.select_skin_texture", "Select a skin texture first."));
	Validate(editor.material);
	RunJob([root = a_root, key = editor.draftKey, request = editor.draftRequest, changes = editor.material, recordFingerprint = editor.recordFingerprint]() -> EditorResult {
		const auto material = Apply({}, changes);
		CheckTextures(material);
		std::optional<SkinMaterials::Fingerprint> fingerprint;
		if (recordFingerprint) {
			// Advisory data only: a diffuse that cannot be read back must not block saving the material.
			try {
				fingerprint = ResourceFingerprint(key);
			} catch (const std::exception& e) {
				logger::warn("[Advanced Skin Editor] {} was not fingerprinted: {}", key, e.what());
			}
		}
		const auto text = Encode(material, fingerprint).dump(2) + "\n";
		const auto relative = SidecarPath(key);
		PublishResource(root, relative, Bytes(text.begin(), text.end()));
		return [key, request, changes, destination = UTF8(root / std::filesystem::u8path(relative))](Skin& a_skin) {
			auto& editor = a_skin.editor;
			// What was edited since the save started stays unsaved. A draft that was discarded since is read from the file again.
			if (editor.draftKey == key && (editor.draftRequest == request || editor.material == changes)) {
				editor.materialBaseline = changes;
				editor.fingerprintWarning.clear();
			}
			a_skin.ReloadFiles(false);
			a_skin.Notify(I18n::GetSingleton()->Format("feature.skin.material_saved_short", { { "path", destination } }, "Saved {path}"));
		};
	},
		true);
}

void Skin::SaveCharacter()
{
	if (!editor.draftTarget)
		throw std::runtime_error(T("feature.skin.character_no_identity", "This character was generated at runtime and has no record to save adjustments for."));
	if (editor.character.name.empty())
		editor.character.name = editor.actorName;
	std::erase_if(editor.character.materials, [](const auto& item) { return item.second.Empty(); });
	RunJob([target = editor.draftTarget, draft = editor.characterDraft, character = editor.character]() -> EditorResult {
		const auto file = UTF8(SkinCharacters::Save(target, character));
		return [target, draft, character, file](Skin& a_skin) {
			auto& editor = a_skin.editor;
			if (editor.draftTarget == target) {
				// The character was left and opened again while the save ran, so the draft is from the old file. Edits made since stay.
				if (editor.characterDraft != draft && !a_skin.CharacterDirty()) {
					// Material edits made since hold the old character too, and undoing one must not bring it back.
					for (auto* history : { &editor.undo, &editor.redo })
						for (auto& step : *history)
							if (step.character == editor.character)
								step.character = character;
					editor.character = character;
				}
				editor.characterBaseline = character;
				a_skin.Invalidate();
			}
			a_skin.Notify(I18n::GetSingleton()->Format("feature.skin.character_saved_short", { { "path", file } }, "Saved {path}"));
		};
	},
		true);
	Invalidate();
}

void Skin::SaveLayer()
{
	if (editor.layer == Layer::Material)
		SaveMaterial(OutputRoot());
	else
		SaveCharacter();
}

void Skin::RevertLayer()
{
	PushUndo({ editor.material, editor.character });
	if (editor.layer == Layer::Material)
		editor.material = editor.materialBaseline;
	else if (editor.layer == Layer::CharacterAll)
		editor.character.all = editor.characterBaseline.all;
	else if (const auto saved = editor.characterBaseline.materials.find(editor.key); saved != editor.characterBaseline.materials.end())
		editor.character.materials[editor.key] = saved->second;
	else
		editor.character.materials.erase(editor.key);
	Invalidate();
}

void Skin::ClearLayer()
{
	PushUndo({ editor.material, editor.character });
	switch (editor.layer) {
	case Layer::Material:
		editor.material = {};
		break;
	case Layer::CharacterAll:
		editor.character.all = {};
		break;
	default:
		editor.character.materials.erase(editor.key);
		break;
	}
	Invalidate();
}

void Skin::PushUndo(const Editor::Draft& a_before)
{
	editor.undo.push_back(a_before);
	if (editor.undo.size() > 64)
		editor.undo.erase(editor.undo.begin());
	editor.redo.clear();
}

void Skin::Undo()
{
	if (editor.undo.empty())
		return;
	editor.redo.push_back({ editor.material, editor.character });
	editor.material = editor.undo.back().material;
	editor.character = editor.undo.back().character;
	editor.undo.pop_back();
	Invalidate();
}

void Skin::Redo()
{
	if (editor.redo.empty())
		return;
	editor.undo.push_back({ editor.material, editor.character });
	editor.material = editor.redo.back().material;
	editor.character = editor.redo.back().character;
	editor.redo.pop_back();
	Invalidate();
}

SkinMaterials::Changes* Skin::LayerChanges(Layer a_layer, bool a_create)
{
	switch (a_layer) {
	case Layer::Material:
		return &editor.material;
	case Layer::CharacterAll:
		return &editor.character.all;
	default:
		if (editor.key.empty())
			return nullptr;
		if (a_create)
			return &editor.character.materials[editor.key];
		const auto found = editor.character.materials.find(editor.key);
		return found == editor.character.materials.end() ? nullptr : &found->second;
	}
}

SkinMaterials::Material Skin::InheritedMaterial(Layer a_layer)
{
	switch (a_layer) {
	case Layer::Material:
		return Resolve({}, settings.DefaultProfile);
	case Layer::CharacterAll:
		return Resolve(EditorMaterials().Base(editor.key), settings.DefaultProfile);
	default:
		return Resolve(Apply(EditorMaterials().Base(editor.key), ScalarsOnly(editor.character.all)), settings.DefaultProfile);
	}
}

Skin::Provenance Skin::ParameterProvenance(size_t a_parameter, Layer a_layer) const
{
	std::array<bool, 3> set{};
	set[0] = editor.material.parameters[a_parameter].has_value();
	if (editor.draftTarget) {
		set[1] = editor.character.all.parameters[a_parameter].has_value();
		const auto found = editor.character.materials.find(editor.key);
		set[2] = found != editor.character.materials.end() && found->second.parameters[a_parameter].has_value();
	}
	Provenance result;
	const auto current = static_cast<size_t>(a_layer);
	result.own = set[current];
	for (size_t layer = 2; layer > current; --layer)
		if (set[layer]) {
			result.overriddenBy = static_cast<Layer>(layer);
			break;
		}
	for (size_t layer = current; layer-- > 0;)
		if (set[layer]) {
			result.inheritedFrom = static_cast<Layer>(layer);
			break;
		}
	return result;
}

Skin::Provenance Skin::TextureProvenance(size_t a_texture, Layer a_layer) const
{
	// Whole-character adjustments cannot hold textures, so only the texture material and the per-texture layer compete.
	std::array<bool, 3> set{};
	set[0] = editor.material.textures[a_texture].mode != TextureMode::Inherit;
	if (editor.draftTarget) {
		const auto found = editor.character.materials.find(editor.key);
		set[2] = found != editor.character.materials.end() && found->second.textures[a_texture].mode != TextureMode::Inherit;
	}
	Provenance result;
	const auto current = static_cast<size_t>(a_layer);
	result.own = set[current];
	if (current < 2 && set[2])
		result.overriddenBy = Layer::CharacterMaterial;
	if (current > 0 && set[0])
		result.inheritedFrom = Layer::Material;
	return result;
}
