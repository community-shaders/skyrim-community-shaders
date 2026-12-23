#pragma once

#include "Utils/NativeHooks.h"
#include "Utils/Setting.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>
#include <cstdint>

/** @brief Provides seamless depth-based blending between terrain and objects to eliminate harsh transitions. */
struct TerrainBlending : Feature
{
private:
	static constexpr std::string_view MOD_ID = "157076";

public:
	/** @brief Binds Enabled to its frame variable. The global is the only instance. */
	TerrainBlending();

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

	/** @brief The settings block the shaders read (the FeatureData copy). Its layout is fixed. */
	struct GpuSettings
	{
		uint32_t Enabled = 1;
		uint32_t pad[3]{};
	};
	STATIC_ASSERT_ALIGNAS_16(GpuSettings);

	/** @brief The CPU settings. Enabled changes the frame's shape (the blend's client, the depth readers' source). */
	struct Settings
	{
		CS::Setting<std::uint32_t> Enabled = 1;
	};

	Settings settings;

	/** @brief The GPU block, with the Enabled the frame follows. */
	GpuSettings GetCommonBufferData() const;

	/**
	 * @brief Whether this frame blends: the adopted Enabled, so the blend's client, the depth table, the GPU block and every reader
	 * switch in one frame. Without frame revisions, the setting itself. Any thread (DCLF's classification reads it too).
	 */
	bool FrameEnabled() const;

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

	/** @brief What the feature decided and from what, for a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	/** @brief Installs rendering hooks for depth and batch rendering after plugin load. */
	virtual void PostPostLoad() override;
	/** @brief Disables the vanilla land fade INI setting after game data is loaded. */
	virtual void DataLoaded() override;

	/** @brief This thread draws the main depth pass now. Another plugin's scene on the game thread is not part of it (State::inWorld). */
	static inline thread_local bool renderDepth = false;
	bool renderTerrainDepth = false;
	bool renderAltTerrain = false;

	/**
	 * True while Extended Materials' terrain virtual texture is active (TerrainVTActive), whether this feature is
	 * loaded and enabled or not: terrain passes are collected for its bake and drawn opaque, with no terrain depth pass or
	 * depth merge. With the toggle on, objects fade into the ground through the RVT instead of terrain fading over
	 * them by depth. Decided once a frame, at the depth prepass.
	 */
	bool useTerrainVT = false;

	/** @brief True when terrain fades over objects by depth (the frame's adopted Enabled), so the blended depth textures are current. */
	bool BlendsDepth() const { return loaded && FrameEnabled() && !useTerrainVT; }

	RE::NiPoint3 eyePosition;

	struct RenderPass
	{
		RE::BSRenderPass* a_pass;
		uint32_t a_technique;
		bool a_alphaTest;
		uint32_t a_renderFlags;
		uint32_t cullMode;
	};

	/**
	 * Distance from the eye within which terrain gets a separate depth pass and can blend over objects: a terrain block whose bound
	 * comes within this of the eye is drawn into the terrain depth and offset into the main depth. Drawcall Limit Fix's GPU test is
	 * the same (kTerrainDepthDistance).
	 */
	static constexpr float kBlendDistance = 1024.0f;
	/** @brief kBlendDistance, under the name Drawcall Limit Fix's terrain classification reads. */
	static constexpr float kTerrainDepthDistance = kBlendDistance;

	/**
	 * @brief True when a landscape pass lies within kBlendDistance of the eye, as its bounding sphere says.
	 * @note The depth prepass and the main pass both use this test, so they agree on which terrain can blend.
	 */
	bool IsNearTerrain(const RE::BSRenderPass* a_pass) const;

	/** @brief True when a pass's geometry belongs to an actor or a loose inventory item, which move over the ground. */
	static bool IsMovable(const RE::BSRenderPass* a_pass);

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
	/**
	 * @brief Blends the main and terrain depth buffers: the render graph's pass at the DepthDone anchor (ORGTerrainBlending), or a
	 * compute shader dispatch and the copy of the main depth into the terrain depth (the mask) on D3D11.
	 */
	void BlendPrepassDepths();

	/**
	 * @brief Runs the main depth pass with Terrain Blending's work around it: the blended depth named in the depth table, the terrain
	 * depth reset, then the blend (the DepthDone anchor). Main::RenderDepth's hook calls it with the engine's function; native's
	 * RenderDepth driver calls it with its own, since the call site's hooks do not reach the engine function there. Render thread.
	 */
	void AroundDepthPass(void (*a_render)(bool, bool), bool a1, bool a2);

	/**
	 * @brief The blended depth's view the depth table and D3D11 readers get (a_16bit: the R16 one): the graph texture's export on
	 * the ORG path, else the D3D11 texture's. Null before either exists.
	 */
	ID3D11ShaderResourceView* GetBlendedDepthSRV(bool a_16bit = false) const;

	/** @brief The mask the terrain draws read at t55: the graph's mask on the ORG path, else the terrain depth (holding the main depth). */
	ID3D11ShaderResourceView* GetMaskSRV() const;

	/** @brief The terrain depth's view for D3D11 draws: the graph texture's current export on the ORG path, else the D3D11 texture's. */
	ID3D11DepthStencilView* GetTerrainDepthDSV() const;

	/**
	 * @brief The D3D11 blended depths, for the D3D11 path or a frame the graph does not blend (ORGTerrainBlending): makes them if needed and,
	 * while the depth table names a blended depth, points it at them.
	 */
	void UseD3D11BlendedDepth();

	// The D3D11 path's blended depths; on the ORG path made only for a frame the graph does not blend (CreateBlendedDepthTextures).
	Texture2D* blendedDepthTexture = nullptr;
	Texture2D* blendedDepthTexture16 = nullptr;

	/** @brief Makes the D3D11 blended depths if they do not exist yet. */
	void CreateBlendedDepthTextures();

	// The D3D11 path's terrain depth. Empty on the ORG path, where ORGTerrainBlending has it.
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
			NativeHooks::ReplacedBy<Main_RenderDepth, BSBatchRenderer__RenderPassImmediately>("the depth pass (Native::RenderDepth, Integrations/TerrainBlending)");

			logger::info("[Terrain Blending] Installed hooks");
		}
	};
};
