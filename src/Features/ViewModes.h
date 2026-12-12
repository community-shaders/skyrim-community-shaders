#pragma once

#include "Buffer.h"
#include "OverlayFeature.h"

/**
 * @brief Hosts the debug views features define through Feature::GetViewModes().
 *
 * The user watches features in the View Modes page and turns their views on: one image view at a
 * time (a Texture or ScreenPass definition, drawn over the whole frame), any number of marker
 * views, and the panels of every watched feature. Views are drawn over the finished frame, after
 * exposure and tonemapping, so their colours mean exactly what their legend says. View Modes does
 * the drawing; features only supply data. Guide: docs/development/view-modes.md.
 */
struct ViewModes : OverlayFeature
{
	virtual std::string GetName() override { return "View Modes"; }
	virtual std::string GetDisplayName() override { return T("feature.view_modes.name", "View Modes"); }
	virtual std::string GetShortName() override { return "ViewModes"; }
	virtual bool IsCore() const override { return true; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.view_modes.description", "Diagnostic views that change what is drawn on screen to show what a feature is doing, so problems can be found by eye."),
			{ T("feature.view_modes.key_feature_1", "Watch features and switch on the debug views they define"),
				T("feature.view_modes.key_feature_2", "Heatmaps, buffer views and labelled markers in the world"),
				T("feature.view_modes.key_feature_3", "Legends that say what every colour means") } };
	}

	struct Settings
	{
		/** @brief Features whose views and panels are listed, by short name. */
		std::vector<std::string> WatchedFeatures;
		/** @brief The full-screen view, as "<feature short name>/<definition id>"; empty for none. */
		std::string ImageView;
		/** @brief Active marker views, same key form as ImageView. */
		std::vector<std::string> MarkerViews;
		float Opacity = 0.85f;
		bool MarkProblemsOnly = false;
		bool ShowMarkerLabels = true;
		/** @brief Markers past this distance are not drawn, to keep busy cells readable. */
		float MarkerMaxDistance = 4096.0f;
	};

	Settings settings;

	/** @brief Mirrors ViewModes::Frame in ViewModes/ScreenPass.hlsli, bound at b0 for every pass. */
	struct alignas(16) FrameCB
	{
		Matrix CameraViewProjInverse;
		float CameraNear;
		float CameraFar;
		float Opacity;
		float pad0;
		uint32_t RenderSize[2];
		uint32_t pad1[2];
	};
	STATIC_ASSERT_ALIGNAS_16(FrameCB);

	/** @brief Mirrors TextureParams in ViewModes/TextureViewCS.hlsl. */
	struct alignas(16) TextureCB
	{
		uint32_t Channels;
		uint32_t Encoding;
		float RangeMin;
		float RangeMax;
		float UvMax[2];
		uint32_t Invert;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(TextureCB);

	/** @brief Mirrors GBufferParams in ViewModes/GBufferCS.hlsl. */
	struct alignas(16) GBufferCB
	{
		Matrix CameraViewInverse;
		uint32_t Mode;
		float MotionScaleMax;
		float pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(GBufferCB);

	/** @brief Mirrors CascadeParams in ViewModes/ShadowCascadesCS.hlsl. */
	struct alignas(16) CascadeCB
	{
		float EndSplitDistances[4];
		float StartSplitDistances[4];
		uint32_t CascadeCount;
		float pad0[3];
	};
	STATIC_ASSERT_ALIGNAS_16(CascadeCB);

	/** @brief The Scene Buffers views; the values mirror the modes in ViewModes/GBufferCS.hlsl. */
	enum class GBufferView : uint32_t
	{
		Albedo,
		Normals,
		Roughness,
		Motion,
		VertexAO,
		SkinMask
	};

	/** @brief View Modes' own Scene Buffers views: the deferred G-buffer, which belongs to no single feature. */
	virtual std::vector<ViewMode::Definition> GetViewModes() override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	/** @brief Captures the main camera's inverse view-projection while it is current, for the present-time passes. */
	virtual void Prepass() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Draws the shared options, then a tab for the Scene Buffers and one per watched feature, with a + tab to watch more. */
	virtual void DrawSettings() override;

	/**
	 * @brief Draws a feature's views as toggles inside its own Debug section, the same rows its
	 * View Modes tab shows. Says how to turn View Modes on when it is not loaded.
	 */
	void DrawFeatureViews(Feature* a_feature);

	/** @brief Draws the active image view and marker views over the frame, then their legends. */
	virtual void DrawOverlay() override;
	/** @brief Mirrors ViewModesSettings in Common/SharedData.hlsli, the last member of the shared feature buffer. */
	struct alignas(16) DrawViewData
	{
		uint32_t DrawView = 0;
		uint32_t pad0[3];
	};
	STATIC_ASSERT_ALIGNAS_16(DrawViewData);
	/** @brief The per-draw view shaders should show this frame; None unless a Draw view is the active image view. */
	DrawViewData GetCommonBufferData() const;

	/** @brief True while an image or marker view is active. */
	virtual bool IsOverlayVisible() const override { return !settings.ImageView.empty() || !settings.MarkerViews.empty(); }

private:
	/** @brief A definition found for a settings key, with the feature that defined it. */
	struct ResolvedView
	{
		Feature* feature = nullptr;
		ViewMode::Definition definition;
	};

	/** @brief Builds the settings key for a feature's definition. */
	static std::string MakeKey(Feature* a_feature, const std::string& a_id);
	/** @brief Finds a loaded feature's definition by key; nullopt when the feature or id is gone. */
	static std::optional<ResolvedView> Resolve(const std::string& a_key);

	/** @brief Creates the overlay texture at the current screen size, replacing one of another size. */
	void EnsureOverlayTexture(uint32_t a_width, uint32_t a_height);
	/** @brief Returns the compiled shader for a path, compiling it on first use; null after a failure. */
	ID3D11ComputeShader* GetShader(const std::wstring& a_path);
	/**
	 * @brief Runs a compute pass into the overlay texture with View Modes' inputs bound, then puts back what was bound.
	 * @param a_bind Binds the pass's own inputs; false skips the pass.
	 * @return False when the pass did not run.
	 */
	bool RunPass(ID3D11ComputeShader* a_shader, const std::function<bool(ID3D11DeviceContext*)>& a_bind);
	/** @brief Draws the image view's result over the frame; false when it produced nothing this frame. */
	bool DrawImageView(const ResolvedView& a_view);
	/** @brief Draws one marker view's markers. */
	void DrawMarkerView(const ResolvedView& a_view);
	/** @brief Draws a view's legend into the current window. */
	void DrawViewLegend(const std::string& a_key, const ViewMode::Definition& a_definition);
	/** @brief Draws the active views' legends in the bottom-left corner while the menu is closed. */
	void DrawLegendWindow(const std::vector<std::pair<std::string, ResolvedView>>& a_views);
	/** @brief Draws a feature's definitions in order, with a sub-heading wherever the group changes. */
	void DrawDefinitionList(Feature* a_feature, const std::vector<ViewMode::Definition>& a_definitions);
	/** @brief Draws one definition's row in the page: its toggle, then its options and legend while active. */
	void DrawDefinitionRow(Feature* a_feature, const ViewMode::Definition& a_definition);

	/** @brief Channels a texture view last displayed with, after one-channel formats were shown as grey; read by its legend. */
	std::unordered_map<std::string, ViewMode::Channels> displayedChannels;
	/** @brief The range the user set for a texture view, by key; the definition's own range until changed. */
	std::unordered_map<std::string, std::pair<float, float>> textureRanges;

	eastl::unique_ptr<Texture2D> overlayTexture;
	eastl::unique_ptr<ConstantBuffer> frameCB;
	eastl::unique_ptr<ConstantBuffer> textureCB;
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	std::unordered_map<std::wstring, winrt::com_ptr<ID3D11ComputeShader>> shaders;
	/** @brief Paths that failed to compile, so they are not retried every frame. Cleared with the shader cache. */
	std::unordered_set<std::wstring> failedShaders;
	/** @brief The main camera's matrix from this frame's Prepass; at present time the cached frame buffer may hold another camera. */
	Matrix mainViewProjInverse;
	/** @brief The main camera's inverse view matrix from this frame's Prepass, for turning view-space normals into world space. */
	Matrix mainViewInverse;
	eastl::unique_ptr<ConstantBuffer> gbufferCB;
	/** @brief Pixels of motion shown as the top of the Motion Vectors scale; a view option, not saved. */
	float motionScaleMax = 32.0f;
	/** @brief Binds a G-buffer target and its decode mode for the Scene Buffers pass; false when the target is missing. */
	bool BindGBufferView(ID3D11DeviceContext* a_context, GBufferView a_view);
	eastl::unique_ptr<ConstantBuffer> cascadeCB;
	/** @brief The sun's cascade splits from the last Shadow Cascades pass, for its legend. */
	CascadeCB lastCascades{};
	/** @brief Binds the sun's cascade splits for the Shadow Cascades pass; false without a sun shadow light (interiors). */
	bool BindCascadeView(ID3D11DeviceContext* a_context);
	/** @brief Draws the Shadow Cascades legend with each cascade's distance range. */
	void DrawCascadeLegend() const;
	/** @brief The main camera's near and far planes from this frame's Prepass. */
	float mainNear = 1.0f;
	float mainFar = 1.0f;
	/** @brief Short name of a tab to open on the next draw, after the user watches a feature. */
	std::string selectTab;
	/** @brief The per-draw view resolved at the last present; published through GetCommonBufferData. */
	ViewMode::DrawView activeDrawView = ViewMode::DrawView::None;
	/** @brief Why the image view drew nothing this frame, shown in its legend instead of a stale image. */
	std::string imageViewProblem;
};
