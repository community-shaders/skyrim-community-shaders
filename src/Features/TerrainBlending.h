#pragma once

#include "Utils/VersionedRelocation.h"

/** @brief Provides seamless depth-based blending between terrain and objects to eliminate harsh transitions. */
struct TerrainBlending : Feature
{
private:
	static constexpr std::string_view MOD_ID = "157076";

public:
	virtual inline std::string GetName() override { return "Terrain Blending"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_blending.name", "Terrain Blending"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainBlending"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_BLENDING"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_blending.description", "Provides seamless blending between terrain and objects, eliminating harsh transitions where objects meet the ground for more natural-looking landscapes."),
			{ T("feature.terrain_blending.key_feature_1", "Seamless terrain-to-object blending transitions"),
				T("feature.terrain_blending.key_feature_2", "Advanced depth buffer manipulation for smooth integration"),
				T("feature.terrain_blending.key_feature_3", "Support for alternative terrain rendering modes"),
				T("feature.terrain_blending.key_feature_4", "Multi-pass rendering optimization for complex scenes"),
				T("feature.terrain_blending.key_feature_5", "Enhanced visual continuity in landscape interactions") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	struct Settings
	{
		uint32_t Enabled = true;
		uint32_t pad[3];
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);

	Settings settings;

	/** @brief Draws the ImGui settings panel for Terrain Blending configuration. */
	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Creates GPU resources including depth textures, blended depth buffers, and stencil states. */
	virtual void SetupResources() override;

	/** @brief Returns the terrain depth vertex shader, compiling on first use. */
	ID3D11VertexShader* GetTerrainVertexShader();
	/** @brief Returns the terrain depth-offset vertex shader, compiling on first use. */
	ID3D11VertexShader* GetTerrainOffsetVertexShader();

	ID3D11VertexShader* terrainVertexShader = nullptr;
	ID3D11VertexShader* terrainOffsetVertexShader = nullptr;

	/** @brief Returns the depth blend compute shader, compiling on first use. */
	ID3D11ComputeShader* GetDepthBlendShader();

	/** @brief Returns the depth merge compute shader, compiling on first use. */
	ID3D11ComputeShader* GetMergeDepthShader();

	/**
	 * @brief Merges depth written after BlendPrepassDepths into the blended depth textures.
	 * @note Unbinds render targets so main depth can be read as an SRV.
	 */
	void MergeSceneDepthIntoBlend();

	/** @brief Installs rendering hooks for depth and batch rendering after plugin load. */
	virtual void PostPostLoad() override;
	/** @brief Disables the vanilla land fade INI setting after game data is loaded. */
	virtual void DataLoaded() override;

	bool renderDepth = false;
	bool renderTerrainDepth = false;
	bool renderAltTerrain = false;

	/**
	 * True while Extended Materials' terrain virtual texture is active (TerrainVTActive), whether this feature is
	 * loaded and enabled or not: terrain passes are collected for its bake and drawn opaque, with no terrain depth pass or
	 * depth merge. With the toggle on, objects fade into the ground through the RVT instead of terrain fading over
	 * them by depth. Decided once a frame, at the depth prepass.
	 */
	bool useTerrainVT = false;

	/** @brief True when terrain fades over objects by depth, so the blended depth textures are current. */
	bool BlendsDepth() const { return loaded && settings.Enabled && !useTerrainVT; }

	RE::NiPoint3 eyePosition;

	struct RenderPass
	{
		RE::BSRenderPass* a_pass;
		uint32_t a_technique;
		bool a_alphaTest;
		uint32_t a_renderFlags;
		uint32_t cullMode;
	};

	/** Distance from the eye within which terrain gets a separate depth pass and can blend over objects. */
	static constexpr float kBlendDistance = 1024.0f;

	/**
	 * @brief True when a landscape pass lies within kBlendDistance of the eye, as its bounding sphere says.
	 * @note The depth prepass and the main pass both use this test, so they agree on which terrain can blend.
	 */
	bool IsNearTerrain(const RE::BSRenderPass* a_pass) const;

	/** @brief True when a pass's geometry belongs to an actor, loose item, container, movable static, furniture or door, which rest on the ground rather than grow out of it. */
	static bool RestsOnGround(const RE::BSRenderPass* a_pass);

	std::vector<RenderPass> renderPasses;
	/** Landscape passes within kBlendDistance, drawn with alpha blending. */
	std::vector<RenderPass> terrainRenderPasses;
	/** Landscape passes beyond kBlendDistance. They have no separate terrain depth, so every pixel they draw
	 *  has blend alpha 1, and they are drawn without alpha blending to save the render-target reads. */
	std::vector<RenderPass> farTerrainRenderPasses;
	/** Frame the pass lists were collected in (State::frameCount). */
	uint passesFrame = 0;

	/** @brief Clears pass lists collected in an earlier frame: a world render that never reached the
	 *  terrain draw leaves them behind, and their geometry may have unloaded since (a cell change). */
	void DropStalePasses();

	/** @brief Applies terrain-specific vertex shader overrides and render target swaps during depth rendering. */
	void TerrainShaderHacks();

	/** @brief Clears the terrain depth stencil buffer to prepare for a new depth pass. */
	void ResetDepth();
	/** @brief Restores the original vertex shader and marks render targets dirty after terrain depth rendering. */
	void ResetTerrainDepth();
	/** @brief Blends the main and terrain depth buffers using a compute shader dispatch. */
	void BlendPrepassDepths();

	Texture2D* blendedDepthTexture = nullptr;
	Texture2D* blendedDepthTexture16 = nullptr;

	RE::BSGraphics::DepthStencilData terrainDepth{};

	ID3D11DepthStencilState* terrainDepthStencilState = nullptr;

	ID3D11ShaderResourceView* depthSRVBackup = nullptr;
	ID3D11ShaderResourceView* prepassSRVBackup = nullptr;

	ID3D11ComputeShader* depthBlendShader = nullptr;
	ID3D11ComputeShader* mergeDepthShader = nullptr;

	/** @brief Releases all cached vertex and compute shaders for recompilation. */
	virtual void ClearShaderCache() override;

	/** @brief Executes deferred terrain and no-blend render passes with appropriate depth and alpha blending states. */
	void RenderTerrainBlendingPasses();

	struct Hooks
	{
		struct Main_RenderDepth
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSBatchRenderer__RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** True once the hooks are in. Extended Materials also installs them when this feature is not loaded, so the
		 *  terrain virtual texture still gets its terrain passes; every blend path then also checks `loaded`. */
		static inline bool installed = false;

		static void Install()
		{
			if (installed)
				return;
			installed = true;

			// To know when we are rendering z-prepass depth vs shadows depth
			stl::write_thunk_call<Main_RenderDepth>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x395, 0x395, 0x3B3));

			// To manipulate the depth buffer write, depth testing, alpha blending
			stl::write_thunk_call<BSBatchRenderer__RenderPassImmediately>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));

			logger::info("[Terrain Blending] Installed hooks");
		}
	};
};
