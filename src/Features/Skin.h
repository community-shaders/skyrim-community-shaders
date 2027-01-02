#pragma once

#include "I18n/I18n.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Skin/Editor/Files.h"
#include "Skin/Editor/ResourceBrowser.h"
#include "Skin/Editor/TextureTools.h"
#include "Skin/Material/Library.h"
#include "Skin/Persistence/Characters.h"
#include "Skin/Runtime/FileJobs.h"
#include "Skin/Runtime/Surfaces.h"
#include "Skin/Runtime/Textures.h"
#include "Snapshot/FrameSnapshot.h"

#include <ORGModuleServices/Async/LatestSlot.h>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

struct Skin : Feature
{
	std::string GetName() override { return "Advanced Skin"; }
	std::string GetDisplayName() override { return T("feature.skin.name", "Advanced Skin"); }
	std::string GetShortName() override { return "Skin"; }
	std::string_view GetShaderDefineName() override { return "CS_SKIN"; }
	std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.skin.summary_texture_materials", "Physically based skin whose materials follow the skin texture, with file-based character adjustments shared across saves."),
			{ T("feature.skin.roughness_fuzz_and_reflectance_controls", "Roughness, fuzz and reflectance controls"), T("feature.skin.detail_normals_with_a_main_uv_region_mask", "Detail normals with a main-UV region mask"),
				T("feature.skin.independent_transmission_and_post_process_sss_strength", "Independent transmission and post-process SSS strength"), T("feature.skin.summary_editor", "In-game material editor with live preview") } };
	}
	bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Lighting; }
	void RestoreDefaultSettings() override;
	void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;
	void LoadSettings(json& a_json) override;
	void SaveSettings(json& a_json) override;
	void Prepass() override;
	void PostPostLoad() override;
	void DataLoaded() override;
	void GameReset() override;
	void DrawMaterialEditor();
	/// Page header subtitle and right-aligned page actions, drawn by the CS Editor beside the page title.
	std::string GetEditorSubtitle();
	void DrawEditorPageActions();
	/**
	 * @brief The wetness of the actor that owns a geometry, from the snapshot: (sweat, waterWetness, positionZ, waterDepth). Zero when
	 * the owner isn't a captured actor.
	 */
	float4 GetWetness(RE::BSGeometry* a_geometry);

	/** @brief Every loaded actor's wetness, sorted by actor. */
	struct WetnessBlock
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::SkinWetness;
		struct Entry
		{
			const RE::TESObjectREFR* actor = nullptr;  // identity only: the render side never dereferences it
			RE::FormID formID = 0;
			float4 wetness{ 0, 0, 0, 0 };
			bool operator==(const Entry&) const = default;
		};
		std::vector<Entry> actors;
		/** @brief Zero for an actor that wasn't captured. a_actor is only a key. */
		float4 Of(const void* a_actor) const;
		bool operator==(const WetnessBlock&) const = default;
	};

	/** @brief The block of the snapshot this thread reads, or null. */
	static std::shared_ptr<const WetnessBlock> HeldWetness();

	struct Settings
	{
		bool EnableSkin = true;
		SkinMaterials::Parameters DefaultProfile;
		std::string DetailTexture = "Data/Shaders/Skin/skin_detail_n.dds";
		float ExtraSkinWetness = 0.0f;
		float WetFadeTime = 10.0f;
		float StartSweat = 0.75f;
		float FullSweat = 0.15f;
		float4 WetParams{ 512.0f, 0.7f, 10.0f, 4.0f };
		/// Mod folder that receives material files saved by the editor; empty means the game's Data folder.
		std::string MaterialOutputFolder;
		bool operator==(const Settings&) const = default;
	} settings;  ///< The render side's. The game side reads the copy in its Inputs.

	struct alignas(16) SkinData
	{
		float4 skinParams;
		float4 skinParams2;
		float4 skinDetailParams;
		float4 sssParams;
		float4 fuzzParams;
		float4 physicalParams;
		float4 wetParams;
	};
	static_assert(sizeof(SkinData) == 112);
	SkinData GetCommonBufferData();

	/// A surface's material, less the wetness.
	struct GeometryMaterial
	{
		float4 materialFlags{ 0, 0, 0, 0 };  ///< t71 bound, t74 bound, t72 is a BC5 normal-only map, thickness.
		SkinData profile{};
		std::array<std::shared_ptr<const SkinTextures::Resource>, SkinMaterials::TextureCount> textures;  ///< Whoever keeps the material keeps them loaded.
		std::optional<float> previewWetness;                                                              ///< The editor's preview sweat, replacing the actor's wetness.
		bool waiting = false;                                                                             ///< A file or texture is still being read and was left out.

		/// The view for t71, t74 and t72, or null.
		ID3D11ShaderResourceView* View(size_t a_index) const
		{
			const auto& texture = textures[a_index];
			return texture && (a_index == 2 || !texture->reconstructNormal) ? texture->view.get() : nullptr;
		}
	};

	/** @brief All that a material needs of a geometry's engine state. An actor's published record has it. Pointers are keys, never followed. */
	struct SurfaceInputs
	{
		const void* property = nullptr;
		const void* material = nullptr;
		const void* textureSet = nullptr;
		const void* diffuse = nullptr;
		const void* normal = nullptr;
		const void* parent = nullptr;
		const void* alpha = nullptr;
		std::uint64_t flags = 0;
		bool blending = false;
		bool compatible = false;
		// Compatible surfaces only:
		RE::ActorHandle owner;
		bool overlay = false;  // SkinSurfaces::IsRaceMenuOverlay
		bool head = false;
		bool thickness = false;
		std::string target;  // SkinCharacters::TargetOf(owner).key
		std::string diffuseKey;
		std::string normalKey;

		/** @brief The pointers, flags and owner: the strings and part flags follow from them. */
		bool SameKeys(const SurfaceInputs& a_other) const;
	};
	using Surface = std::shared_ptr<const SurfaceInputs>;
	/**
	 * @brief A geometry's surface as a_property draws it, which for a menu's second layer is not the geometry's own. Returns a_previous
	 * while its keys hold. Any thread that may read the geometry, so it looks up no handles.
	 */
	static Surface ReadSurface(RE::BSGeometry& a_geometry, RE::BSShaderProperty* a_property, const Surface& a_previous = {});
	/** @brief Skin off for a surface that isn't compatible. Ask again when MaterialRevision changes, or if waiting, when FinishedLoads does. Game side. */
	GeometryMaterial ResolveMaterial(const SurfaceInputs& a_surface);
	/** @brief Changes with the settings, the drafts and the character files. Game side. */
	uint64_t MaterialRevision() const { return inputs->revision + characters->revision; }
	/** @brief Game side, as of the last capture. */
	uint64_t FinishedLoads() const { return finishedLoads; }
	/// The detail normal sampler (s15).
	static D3D11_SAMPLER_DESC DetailSamplerDesc();
	enum class Layer
	{
		Material,          ///< The texture material file shared by everyone showing the texture.
		CharacterAll,      ///< Scalars applied to every skin surface of one character.
		CharacterMaterial  ///< Changes applied to one character while it shows one texture.
	};
	/// Where the value a control shows comes from, relative to the layer being edited.
	struct Provenance
	{
		bool own = false;                    ///< This layer sets it.
		std::optional<Layer> overriddenBy;   ///< A higher layer of the selected character sets it too.
		std::optional<Layer> inheritedFrom;  ///< Lower layer supplying it; empty for the common settings.
	};

private:
	/**
	 * @brief What the game side reads of the settings and the editor: the render side posts a whole new one at every change
	 * (Invalidate), and the capture takes the newest.
	 */
	struct Inputs
	{
		Settings settings;
		uint64_t revision = 0;
		uint64_t materialFiles = 0;  ///< Changes when the files must be read again, as textureFiles does.
		uint64_t textureFiles = 0;
		bool editorOpen = false;  ///< The drafts below preview only while the editor is open.
		std::string draftKey;
		SkinMaterials::Changes material;
		std::string draftTarget;
		SkinCharacters::Customization character;
		float previewWetness = -1.0f;
	};
	using MaterialCache = SkinFiles::Cache<SkinLibrary::Entry>;
	using TextureCache = SkinFiles::Cache<SkinTextures::Resource>;
	/** @brief The texture materials as one side sees them: its cache of the files, under the editor's draft. Made for one call. */
	struct Materials
	{
		MaterialCache& files;
		bool editorOpen;
		const std::string& draftKey;
		const SkinMaterials::Changes& draft;
		bool waiting = false;  ///< A file asked for is still being read; its last content, or none, was used.

		/// Never null: an empty entry while the first read is under way.
		SkinLibrary::Pointer Find(const std::string& a_key);
		SkinMaterials::Material Base(const std::string& a_key);
		bool HasMaterialOverride(const std::string& a_key);
		bool HasOverride(const std::string& a_key, const SkinCharacters::Customization* a_customization);
		std::string ActiveKey(const std::string& a_diffuseKey, const std::string& a_normalKey, const SkinCharacters::Customization* a_customization);
		SkinMaterials::Material Compose(const std::string& a_key, const SkinCharacters::Customization* a_customization);
	};
	static void Capture(Snapshot::Builder& a_builder);
	/** @brief Fills WetnessBlock and steps the fades by the update's game time. Game side. */
	void CaptureWetness(Snapshot::Builder& a_builder);
	// NPCs are read once a lane step (Simulation::NpcGeneration). The game time since the last read is their fade.
	Snapshot::LaneStep wetnessNpcGeneration;
	float wetnessNpcFadeSeconds = 0.0f;
	struct Editor
	{
		struct Surface
		{
			std::string diffuseKey;
			std::string normalKey;
			SkinSurfaces::Description description;
		};
		/** @brief What the editor shows of an actor. */
		struct Shown
		{
			RE::ActorHandle actor;
			std::string name;
			SkinCharacters::Target target;
			std::vector<Surface> surfaces;
		};
		struct Draft
		{
			SkinMaterials::Changes material;
			SkinCharacters::Customization character;
			bool operator==(const Draft&) const = default;
		};
		enum class Source
		{
			None,
			Player,
			Console
		};
		Layer layer = Layer::Material;
		int section = 0;
		Source source = Source::None;
		RE::ActorHandle actor;
		std::string actorName;
		std::vector<Surface> surfaces;
		uint32_t lastRefresh = 0;
		bool refreshing = false;  ///< RefreshSurfaces waits for the game thread.
		std::string filter;
		std::string key;            ///< Selected skin texture.
		std::string draftKey;       ///< The texture the draft is of. Differs from key while that texture's file is read.
		uint64_t draftRequest = 0;  ///< The newest LoadMaterialDraft. An older one's result is dropped.
		SkinMaterials::Changes material, materialBaseline;
		std::string fingerprintWarning;
		bool recordFingerprint = true;
		SkinCharacters::Target draftTarget;
		SkinCharacters::Customization character, characterBaseline;
		uint64_t characterDraft = 0;  ///< Counts the character drafts that were opened, so a save knows whether its own is still open.
		std::vector<Draft> undo, redo;
		SkinEditor::TextureTools tools;
		SkinEditor::ResourceBrowser browser;
		std::string toolsOutput;  ///< Resource path the texture tools write to.
		bool toolsWindow = false;
		SkinTextures::Resource thumbnail;
		std::string thumbnailKey;
		std::string generatedDDS;
		bool building = false;  ///< The texture tools' DDS is being made.
		bool generatedDetail = false;
		bool open = false;
		bool discardConfirmed = false;
		std::function<void()> pendingAction;
		bool clearRequested = false;
		bool showProblems = false;
		bool editGesture = false;
		float previewWetness = -1.0f;
		int channel = 0;
		int texturePreview = 0;
		int textureRoleFilter = 0;
		uint32_t worldsEnded = 0;  ///< The worldsEnded this editor followed.
	};
	/// What a file job hands back to the editor. Runs on the thread that draws the menu.
	using EditorResult = std::function<void(Skin&)>;

	// The game side's: the captures, and the resolves of Drawcall Limit Fix's game half.
	std::unique_ptr<const Inputs> inputs = std::make_unique<Inputs>();
	SkinCharacters::Snapshot characters = std::make_shared<const SkinCharacters::State>();
	MaterialCache library{ &SkinLibrary::Read };
	TextureCache textures{ &SkinTextures::Load };
	std::vector<WetnessBlock::Entry> actorWetness;  ///< Each actor's, sorted as the block, from which the next capture fades.
	uint64_t finishedLoads = 0;                     ///< SkinFiles::FinishedLoads at the last capture.
	uint32_t lastPrune = 0;                         ///< a render frame

	// The render side's: the settings, the editor and the menu.
	Editor editor;
	MaterialCache editorLibrary{ &SkinLibrary::Read };
	TextureCache debugTextures{ &SkinTextures::Load };
	Settings postedSettings;  ///< The settings of the last Inputs.
	uint64_t revision = 0, materialFiles = 0, textureFiles = 0;

	// Between them.
	org::async::LatestSlot<Inputs> postedInputs;
	std::atomic<uint32_t> worldsEnded{ 0 };  ///< GameReset counts; the editor lets go of its character.

	/** @brief Posts new Inputs. Render side, after every change of the settings or the drafts. */
	void Invalidate();
	/** @brief Invalidate, and the material files are read again; with a_textures also the textures. */
	void ReloadFiles(bool a_textures);
	/** @brief Game side. */
	void TakeInputs();
	const SkinCharacters::Customization* EditorCustomization() const;
	Materials EditorMaterials() { return { editorLibrary, editor.open, editor.draftKey, editor.material }; }
	static SkinData MakeData(const Settings& a_settings, const SkinMaterials::Material& a_material, bool a_head);

	// Editor
	/**
	 * @brief Runs a_work as a file job. What it returns runs on the menu's thread once the job is done (TakeEditorResults); if it throws, the
	 * message is shown and a_failed runs instead. a_save: it writes a player's file, so the game's exit waits for it.
	 */
	void RunJob(std::function<EditorResult()> a_work, bool a_save = false, EditorResult a_failed = {});
	/** @brief Also drops the character of a world that ended. */
	void TakeEditorResults();
	static RenderGraph::Frame::EventQueue<EditorResult, 64>& EditorResults();
	bool MaterialDirty() const;
	bool CharacterDirty() const;
	bool LayerDirty(Layer a_layer) const;
	bool LayerAvailable(Layer a_layer) const;
	const char* LayerLabel(Layer a_layer) const;
	void Notify(const std::string& a_message, bool a_error = false) const;
	void ChangeEditor(bool a_discards, std::function<void()> a_action);
	/** @brief Reads the actor a_find returns on the game thread, then runs a_take on the menu's thread. a_find may throw a message to show. */
	void ReadActor(std::function<RE::NiPointer<RE::Actor>()> a_find, std::function<void(Skin&, const Editor::Shown&)> a_take);
	/** @brief Game thread. Walks the actor's 3D. */
	static Editor::Shown ShownBy(RE::Actor* a_actor);
	void SelectActor(Editor::Source a_source);
	void ShowActor(const Editor::Shown& a_shown, Editor::Source a_source);
	void RefreshSurfaces();
	void SelectKey(const std::string& a_key);
	void LoadMaterialDraft(const std::string& a_key, bool a_clearHistory = true);
	void SaveMaterial(const std::filesystem::path& a_root);
	std::filesystem::path OutputRoot() const;
	void SaveCharacter();
	void SaveLayer();
	void RevertLayer();
	void ClearLayer();
	void ReloadResources();
	void PushUndo(const Editor::Draft& a_before);
	void Undo();
	void Redo();
	SkinMaterials::Changes* LayerChanges(Layer a_layer, bool a_create = false);
	SkinMaterials::Material InheritedMaterial(Layer a_layer);
	Provenance ParameterProvenance(size_t a_parameter, Layer a_layer) const;
	Provenance TextureProvenance(size_t a_texture, Layer a_layer) const;
	void DrawTargetBar();
	void DrawProblems();
	void DrawTextureList();
	void DrawTexturePanel();
	void DrawTextureHeader();
	void DrawLayerStack();
	void DrawLayerToolbar();
	void DrawLayerNote();
	void DrawMaterialControls();
	void DrawParameters(SkinMaterials::Changes& a_changes, const SkinMaterials::Material& a_inherited);
	void DrawTextureInputs(SkinMaterials::Changes& a_changes, const SkinMaterials::Material& a_inherited);
	void DrawTextureChannels(const SkinMaterials::Material& a_material);
	void DrawTextureTools();
	void DrawEditorDialogs();
	void DrawGlobalSettings();
	/** @brief a_own: the reference's own water height, -NI_INFINITY when it has none. */
	float GetWaterHeight(float a_own, const RE::NiPoint3& a_pos);
};
