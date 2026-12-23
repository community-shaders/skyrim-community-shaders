#pragma once

#include "I18n/I18n.h"
#include "Skin/Editor/Files.h"
#include "Skin/Editor/ResourceBrowser.h"
#include "Skin/Editor/TextureTools.h"
#include "Skin/Material/Library.h"
#include "Skin/Persistence/Characters.h"
#include "Skin/Runtime/Surfaces.h"
#include "Skin/Runtime/Textures.h"
#include "Snapshot/FrameSnapshot.h"

#include <mutex>
#include <vector>

struct Skin : Feature
{
	static Skin* GetSingleton()
	{
		static Skin singleton;
		return &singleton;
	}
	/** @brief Start-up: Skin's rows in the holder table (Snapshot/Holders.h). */
	static bool RegisterHolders();
	/** @brief Main thread, at the world's end: drops the geometry entries no editor surface names, as a prune does once they aged. */
	static void LeaveWorld();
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
	void SetupResources() override;
	void DataLoaded() override;
	void GameReset() override;
	void DrawMaterialEditor();
	/// Page header subtitle and right-aligned page actions, drawn by the CS Editor beside the page title.
	std::string GetEditorSubtitle();
	void DrawEditorPageActions();
	void SetShaderResources(ID3D11DeviceContext* a_context);
	void BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass);
	void RestoreSampler();
	/**
	 * @brief Per-geometry wetness (sweat, water submersion, fade) of the actor that owns a geometry, from the adopted snapshot's
	 * WetnessBlock (native's game half reads the snapshot it builds). Public for Drawcall Limit Fix, which fills the per-geometry
	 * value for the draws it records: from its game half in native, at SetupGeometry and the frame start in guest.
	 * @return (sweat, waterWetness, positionZ, waterDepth); zero for a geometry no captured actor owns.
	 */
	float4 GetWetness(RE::BSGeometry* a_geometry);

	/** @brief Every loaded actor's wetness for the update, taken on the game side (CaptureWetness). Sorted by actor. */
	struct WetnessBlock
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::SkinWetness;
		struct Entry
		{
			const RE::TESObjectREFR* actor = nullptr;  // identity only: the render side never dereferences it
			float4 wetness{ 0, 0, 0, 0 };
			bool operator==(const Entry&) const = default;
		};
		std::vector<Entry> actors;
		bool operator==(const WetnessBlock&) const = default;
	};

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
	} settings;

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
	struct alignas(16) PerGeometryData
	{
		float4 skinPerGeometry;
		float4 materialFlags;
		SkinData profile;
	};
	static_assert(sizeof(SkinData) == 112);
	static_assert(sizeof(PerGeometryData) == 144);
	SkinData GetCommonBufferData();

	/// A geometry's material as SetupGeometry binds it, less the wetness.
	struct GeometryMaterial
	{
		float4 materialFlags{ 0, 0, 0, 0 };  ///< t71 bound, t74 bound, t72 is a BC5 normal-only map, thickness.
		SkinData profile{};
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, SkinMaterials::TextureCount> views;  ///< t71, t74 and t72; null when absent.
		std::optional<float> previewWetness;                             ///< The editor's preview sweat, replacing the actor's wetness.
	};
	/**
	 * @brief Resolves a geometry's material exactly as SetupGeometry does, without binding anything. Public for Drawcall Limit Fix,
	 * whose draws never reach SetupGeometry. Observes the geometry, so a new one is prepared at the next Prepass. Render thread.
	 */
	GeometryMaterial ResolveGeometryMaterial(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property);

	/**
	* @brief Everything ResolveGeometryMaterial and the owner check read from a geometry's engine state, taken at once: the simulation
	* publication's surface record, made where the actor's record is made. Pointers are keys, never followed.
	*/
	struct SurfaceInputs
	{
		const void* property = nullptr;
		const void* material = nullptr;
		const void* textureSet = nullptr;
		const void* diffuse = nullptr;
		const void* normal = nullptr;
		const void* parent = nullptr;
		const void* alpha = nullptr;
		std::uint64_t flags = 0;  // the property's flags
		bool blending = false;    // the alpha property blends
		bool compatible = false;  // SkinMaterials::IsCompatible
		RE::ActorHandle owner;    // SkinSurfaces::Owner (compatible surfaces only)
		// Compatible surfaces only:
		bool overlay = false;  // SkinSurfaces::IsRaceMenuOverlay
		bool head = false;
		bool thickness = false;
		std::string target;  // SkinCharacters::TargetOf(owner).key
		std::string diffuseKey;
		std::string normalKey;

		/** @brief The pointers, flags and owner: the strings and part flags follow from them. */
		bool SameKeys(const SurfaceInputs& a_other) const;
		bool operator==(const SurfaceInputs&) const = default;
	};
	/** @brief The keys, flags and owner of a_geometry's surface. Any thread that may read the geometry. */
	static void ReadSurfaceKeys(RE::BSGeometry* a_geometry, SurfaceInputs& a_out);
	/** @brief The whole surface: ReadSurfaceKeys, then the texture keys, part flags and target. */
	static SurfaceInputs ReadSurface(RE::BSGeometry* a_geometry);
	/** @brief ResolveGeometryMaterial from a surface record instead of the engine. a_geometry is a key the entry holds. Locked. */
	GeometryMaterial ResolveGeometryMaterial(RE::BSGeometry* a_geometry, const SurfaceInputs& a_inputs);
	/**
	 * @brief Changes whenever ResolveGeometryMaterial could return something else for a geometry whose property, material,
	 * textures and parent are unchanged. Drawcall Limit Fix keeps a geometry's material until it changes. Render thread.
	 */
	uint64_t MaterialRevision();
	/// The detail normal sampler (s15) that SetupResources creates.
	static D3D11_SAMPLER_DESC DetailSamplerDesc();
	/// What the last SetupGeometry uploaded to b7, for Drawcall Limit Fix's parity checks. Render thread.
	PerGeometryData lastGeometryData{};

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
	struct TextureEntry
	{
		SkinTextures::Resource resource;
		bool prepared = false;
	};
	struct GeometryEntry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::BSShaderProperty> property;  ///< Held when observed live; null when observed from a surface record.
		const void* propertyKey = nullptr;
		bool compatible = false;  ///< The surface record's IsCompatible, for an entry observed from it.
		const RE::BSShaderMaterial* materialPointer = nullptr;
		const RE::BSTextureSet* textureSet = nullptr;
		const RE::NiSourceTexture* diffuse = nullptr;
		const RE::NiSourceTexture* normal = nullptr;
		RE::NiAVObject* parent = nullptr;
		RE::ActorHandle actor;
		std::string target;  ///< `SkinCharacters::Target::key` of the owner; empty when it has none.
		std::string diffuseKey;
		std::string normalKey;
		std::string activeKey;
		SkinMaterials::Material effective;
		std::array<std::shared_ptr<TextureEntry>, SkinMaterials::TextureCount> textures;
		std::string diagnostic;
		uint32_t frame = 0;
		uint64_t revision = 0;
		uint64_t characterRevision = 0;
		bool ready = false;
		bool head = false;
		bool thickness = false;
		bool stale = false;  ///< Its actor no longer owns it, or its property is not a skin's (RevalidateOwners).
	};
	/**
	 * @brief Marks the entries whose actor no longer owns the geometry, or whose property is not compatible: walks actors' 3D and
	 * reads properties, so it is game-side work. Native runs it at the snapshot capture, guest at Prepass.
	 */
	void RevalidateOwners(const Snapshot::FrameSnapshot* a_snapshot = nullptr);
	/** @brief Drops entries no draw observed for 600 render frames. Game side in native (the capture), Prepass in guest. Locked. */
	void PruneGeometries();
	/** @brief Whether a_entry is stale: its actor no longer owns a_geometry, or its property is not compatible. Game-side reads, no lock. */
	static bool IsStale(RE::BSGeometry* a_geometry, const GeometryEntry& a_entry);
	static void Capture(Snapshot::Builder& a_builder);
	/**
	 * @brief Fills WetnessBlock: reads each loaded actor's stamina, water and position, and steps its fades by the update's game
	 * time. Game side, under the lock.
	 */
	void CaptureWetness(Snapshot::Builder& a_builder);
	/** @brief An actor's fading wetness. Game side. */
	struct ActorWetnessCacheEntry
	{
		const RE::TESObjectREFR* actor = nullptr;  // identity check only; never dereferenced from the cache
		float4 wetness{ 0, 0, 0, 0 };
		uint32_t capture = 0;  // the wetness capture that last saw the actor
	};
	uint32_t wetnessCaptures = 0;
	// The NPCs' entries, read once a lane step (Simulation::NpcGeneration) and reused until the next; the fade time between.
	Snapshot::LaneStep wetnessNpcGeneration;
	float wetnessNpcFadeSeconds = 0.0f;
	uint32_t wetnessNpcCapture = 0;  // the capture of the last NPC read
	std::vector<WetnessBlock::Entry> wetnessNpcEntries;
	struct Editor
	{
		struct Surface
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			std::string diffuseKey;
			std::string normalKey;
			SkinSurfaces::Description description;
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
		std::string filter;
		std::string key;  ///< Selected skin texture; the material draft always belongs to it.
		std::string draftKey;
		SkinMaterials::Changes material, materialBaseline;
		std::string fingerprintWarning;
		bool recordFingerprint = true;
		SkinCharacters::Target draftTarget;
		SkinCharacters::Customization character, characterBaseline;
		std::vector<Draft> undo, redo;
		SkinEditor::TextureTools tools;
		SkinEditor::ResourceBrowser browser;
		std::string toolsOutput;  ///< Resource path the texture tools write to.
		bool toolsWindow = false;
		SkinTextures::Resource thumbnail;
		std::string thumbnailKey;
		std::string generatedDDS;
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
	};
	std::recursive_mutex mutex;
	std::unordered_map<RE::BSGeometry*, GeometryEntry> geometries;
	std::unordered_map<std::string, std::shared_ptr<TextureEntry>> textures;
	std::unordered_map<std::string, SkinLibrary::Pointer> library;
	std::unordered_map<uint32_t, ActorWetnessCacheEntry> actorWetnessMap;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, SkinMaterials::TextureCount> pendingViews;
	winrt::com_ptr<ID3D11SamplerState> detailSampler;
	winrt::com_ptr<ID3D11SamplerState> savedSampler;
	bool samplerBound = false;
	eastl::unique_ptr<ConstantBuffer> PerGeometryCB;
	PerGeometryData uploadedPerGeometryData{};
	bool perGeometryUploaded = false;
	Editor editor;
	uint64_t revision = 1;
	uint64_t characterRevision = 0;
	uint64_t preparedRevision = 0;  ///< Counts Prepass's changes to geometry entries and textures.
	/// What ResolveGeometryMaterial reads besides a geometry's entry, as MaterialRevision last saw it.
	struct MaterialInputs
	{
		uint64_t revision = 0, characterRevision = 0, preparedRevision = 0;
		bool enableSkin = false;
		SkinMaterials::Parameters defaultProfile;
		float extraSkinWetness = 0.0f;
		float4 wetParams;
		bool editorOpen = false;
		float previewWetness = -1.0f;
		std::string draftKey, draftTarget;
		bool operator==(const MaterialInputs&) const = default;
	} materialInputs;
	uint64_t materialRevision = 0;
	bool texturesDirty = false;
	uint32_t lastPrune = 0;         ///< the render frame of the last geometry prune
	uint32_t lastTexturePrune = 0;  ///< the render frame of the last texture prune

	void Invalidate(bool a_resources = false);
	std::shared_ptr<TextureEntry> RequestTexture(const std::string& a_path);
	SkinLibrary::Pointer FindMaterial(const std::string& a_key);
	SkinMaterials::Material BaseMaterial(const std::string& a_key);
	bool HasMaterialOverride(const std::string& a_key);
	bool HasOverride(const std::string& a_key, const SkinCharacters::Customization* a_customization);
	std::string ResolveActiveKey(const std::string& a_diffuseKey, const std::string& a_normalKey, const SkinCharacters::Customization* a_customization);
	const SkinCharacters::Customization* EditorCustomization() const;
	const SkinCharacters::Customization* FindCustomization(const std::string& a_target, const SkinCharacters::State& a_state) const;
	SkinMaterials::Material Compose(const std::string& a_key, const SkinCharacters::Customization* a_customization, Layer a_upTo);
	void Prepare(GeometryEntry& a_entry, const SkinCharacters::State& a_state);
	SkinData MakeData(const SkinMaterials::Material& a_material, bool a_head) const;
	GeometryEntry& Observe(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property);
	GeometryEntry& Observe(RE::BSGeometry* a_geometry, const SurfaceInputs& a_inputs);
	GeometryMaterial MaterialOf(GeometryEntry& a_entry, GeometryMaterial a_result);

	// Editor
	bool MaterialDirty() const;
	bool CharacterDirty() const;
	bool LayerDirty(Layer a_layer) const;
	bool LayerAvailable(Layer a_layer) const;
	const char* LayerLabel(Layer a_layer) const;
	void Notify(const std::string& a_message, bool a_error = false) const;
	void ChangeEditor(bool a_discards, std::function<void()> a_action);
	void SelectActor(RE::Actor* a_actor, Editor::Source a_source);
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
	float GetWaterHeight(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos);
	/** @brief GetWaterHeight with the reference's own water height already read (a_own; -NI_INFINITY when it has none). */
	static float WaterHeightAt(float a_own, const RE::NiPoint3& a_pos);
	struct Hooks
	{
		struct SetupGeometry
		{
			static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_flags);
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct RestoreGeometry
		{
			static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_flags);
			static inline REL::Relocation<decltype(thunk)> func;
		};
	};
};
