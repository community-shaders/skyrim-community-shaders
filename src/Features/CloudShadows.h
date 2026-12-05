#pragma once

#include "CloudCaptureWindow.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Game.h"

struct CloudShadows : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139185";

public:
	static constexpr int kMaxCloudLayers = 32;

	/**
	* @brief Cloud Shadows' snapshot block: the sky's state and its cloud layers' geometry, captured on the game thread. The layer
	* keys identify the engine's cloud geometry by address only; nothing dereferences them.
	*/
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::CloudShadows;

		bool climate = false;                                  // the sky has a current climate
		std::uint32_t layerCount = 0;                          // the cloud layers that draw, at most kMaxCloudLayers
		std::array<Snapshot::EngineRef, kMaxCloudLayers> layers{};  // each layer's geometry, held as a key (never dereferenced)
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block from the sky. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	struct alignas(16) Settings
	{
		float Opacity = 0.5f;
		float pad[3];
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Cloud Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.cloud_shadows.name", "Cloud Shadows"); }
	virtual inline std::string GetShortName() override { return "CloudShadows"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual inline std::string_view GetShaderDefineName() override { return "CLOUD_SHADOWS"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.cloud_shadows.description", "Adds realistic cloud shadows that move across the landscape, creating dynamic lighting changes as clouds pass overhead, enhancing atmospheric immersion."),
			{ T("feature.cloud_shadows.key_feature_1", "Dynamic cloud shadow projection on terrain and objects"),
				T("feature.cloud_shadows.key_feature_2", "Configurable shadow opacity for artistic control"),
				T("feature.cloud_shadows.key_feature_3", "Real-time shadow movement synchronized with cloud motion"),
				T("feature.cloud_shadows.key_feature_4", "Cubemap-based shadow calculation for accurate projection"),
				T("feature.cloud_shadows.key_feature_5", "Enhanced sky rendering integration") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	bool overrideSky = false;
	/** @brief Set for a cloud layer drawn outside the reflections capture, which binds that layer's occlusion at t26. */
	bool bindLayerSelfShadow = false;
	/**
	 * @brief Applies sky shader render state overrides for cloud shadow capture.
	 *
	 * When overrideSky is set, redirects rendering to the cloud occlusion cubemap
	 * and configures the appropriate blend state and depth resources. For every
	 * cloud layer it also binds the cloud occlusion read by cloud self shadowing (t26).
	 */
	void SkyShaderHacks();

	/**
	 * @brief Drawcall Limit Fix's sky family latched a face's cloud draw of a_layer, which the render graph draws into that layer's face
	 * after the batch: the face's bookkeeping as SkyShaderHacks keeps it, and the layer's face cleared for the graph's draws.
	 * @param side Cubemap face index (0-5).
	 * @param layer Cloud layer (0 to kMaxCloudLayers - 1).
	 */
	void NoteGraphCloudLayer(int side, int layer);

	Texture2D* texCloudShadowLayers[kMaxCloudLayers] = {};
	ID3D11RenderTargetView* cloudShadowLayerRTVs[kMaxCloudLayers][6] = {};
	// The D3D11 occlusion copy: null on the ORG path (OcclusionCopy makes it).
	Texture2D* texCubemapCloudOccCopy = nullptr;

	UINT cubemapMipLevels = 1;
	int currentLayerForDraw = 0;

	uint32_t renderedLayersMask[6] = {};
	uint32_t globalRenderedMask = 0;
	int previouslyRenderedSide = -1;
	/** @brief Set once the occlusion has been cleared for a weather without cloud layers. */
	bool occlusionClearedWithoutClouds = false;

	ID3D11BlendState* cloudShadowBlendState = nullptr;

	/** @brief Faces the reflections camera captures per frame and frames per full cube. */
	static constexpr uint32_t kCaptureFacesPerFrame = 2;
	static constexpr uint32_t kCaptureFramesPerCube = 6 / kCaptureFacesPerFrame;

	/** @brief The occlusion is bound at t25 only while this reports it current, on the CaptureFrame clock. */
	CloudCaptureWindow captureWindow{ .framesPerCube = kCaptureFramesPerCube };

	/**
	 * @brief The capture window's clock: render frames that adopted a new snapshot. A repeated render draws no faces, so it is
	 * not a gap. Render thread.
	 */
	uint32_t CaptureFrame();
	/** @brief Whether the occlusion holds a full cube of the current sky (captureWindow on the CaptureFrame clock). Render thread. */
	bool OcclusionCurrent() { return captureWindow.IsCurrent(CaptureFrame()); }
	/** @brief Set when a face of the layer chain was written since the occlusion was last copied for binding. */
	bool occlusionChanged = true;

public:
	using LayerOpPoint = ORGCloudShadows::LayerOpPoint;

private:
	Util::FrameChecker frameChecker;
	Util::FrameChecker frame_checker[6];
	uint32_t captureFrame = 0;
	uint64_t captureFrameRender = UINT64_MAX;

	/** @brief Face a_face of layer a_layer cleared: queued for a_point's anchor, else (point D3D11, or outside graph mode) on D3D11 after what is queued. */
	void ClearLayerFace(int a_layer, int a_face, LayerOpPoint a_point);
	/** @brief Face a_face of layer a_from copied into layer a_to: queued for a_point's anchor, else on D3D11 after what is queued. */
	void CopyLayerFace(int a_to, int a_from, int a_face, LayerOpPoint a_point);
	/** @brief Before a D3D11 use of the layers: what the graph has queued, done on D3D11 first. */
	void FlushQueuedLayerOps();
	/** @brief Binds the occlusion at t25 for pixel and compute shaders, or null when it is not current. */
	void BindOcclusion();

public:
	/** @brief Creates cubemap textures, SRVs, RTVs, and blend state for cloud shadow rendering. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for cloud shadow opacity. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	Settings GetCommonBufferData();

	/**
	 * @brief Clears the cloud occlusion render target for a given cubemap face if not yet cleared this frame.
	 * @param side Cubemap face index (0-5).
	 * @param a_point Where its clears and copies go: the next run of that anchor (ORGCloudShadows::QueueLayerOp), or D3D11.
	 */
	void CheckResourcesSide(int side, LayerOpPoint a_point = LayerOpPoint::D3D11);
	/**
	 * @brief Copies a finished face's layers into the faces that have not drawn them, and its top layer into the last layer.
	 * @param side Cubemap face index (0-5).
	 * @param a_point Where its copies go, as for CheckResourcesSide.
	 */
	void PropagateToCompletion(int side, LayerOpPoint a_point = LayerOpPoint::D3D11);

	/** @brief Layer operations done on D3D11, in order: the graph's queue taken back (ORGCloudShadows::TakeLayerOps). */
	void ApplyLayerOps(const std::vector<ORGCloudShadows::LayerOp>& a_ops);
	/**
	 * @brief Checks if the current sky render pass is rendering clouds to the reflections cubemap and flags it for override.
	 * @param Pass The BSRenderPass being set up for rendering.
	 */
	int FindCloudLayer(const void* a_geometry);
	void ModifySky(RE::BSRenderPass* Pass);
	/** @brief The same, for a pass of a reflection face (a_reflectionFace) or of another view, whatever the shadow state's target. */
	void ModifySky(RE::BSRenderPass* Pass, bool a_reflectionFace);
	/** @brief The same from a sky object's type and its geometry, used only as a key (DCLF's native sky reads captured values). */
	void ModifySky(std::uint32_t a_skyObjectType, const void* a_geometry, bool a_reflectionFace);

	/** @brief Copies the cloud occlusion cubemap and binds it for the reflections prepass while a capture is current. */
	virtual void ReflectionsPrepass() override;
	/** @brief Completes the captured faces and binds the cloud occlusion for this frame's draws while a capture is current. */
	virtual void EarlyPrepass() override;

	/**
	 * @brief The cloud occlusion cubemap's view (t25, t26): the render graph's export on the ORG path, else the D3D11 copy. Null
	 * before either exists.
	 */
	ID3D11ShaderResourceView* OcclusionSRV() const;

	/** @brief The D3D11 occlusion copy, made the first time the D3D11 path needs it (filled from the first layer then). */
	Texture2D* OcclusionCopy();

	/** @brief Installs the BSSkyShader hooks and reserves the ORG path's anchor after all plugins have loaded. */
	virtual void PostPostLoad() override;

	struct Hooks
	{
		struct BSSkyShader_SetupMaterial
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSSkyShader_SetupMaterial>(RE::VTABLE_BSSkyShader[0]);
			logger::info("[Cloud Shadows] Installed hooks");
		}
	};
};
