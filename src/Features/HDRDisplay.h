#pragma once

#include "Buffer.h"
#include "Feature.h"

#include <DirectXMath.h>
#include <dxgi.h>
#include <functional>
#include <mutex>
#include <unordered_map>

struct HDRDisplay : public Feature
{
private:
	static constexpr std::string_view MOD_ID = "179371";

public:
	virtual inline std::string GetName() override { return "HDR Display"; }
	virtual std::string GetDisplayName() override { return T("feature.hdr_display.name", "HDR Display"); }
	virtual inline std::string GetShortName() override { return "HDRDisplay"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetCategory() const override { return "Display"; }
	virtual inline bool IsCore() const override { return false; }

	virtual inline std::string_view GetShaderDefineName() override { return "HDR_OUTPUT"; }
	/** @brief Returns true for ImageSpace and Sky shader types. */
	virtual inline bool HasShaderDefine(RE::BSShader::Type shaderType) override
	{
		return shaderType == RE::BSShader::Type::ImageSpace || shaderType == RE::BSShader::Type::Sky;
	}

	/** @brief Returns a localized description and key feature bullet points for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.hdr_display.description", "Real High Dynamic Range output for HDR displays."),
			{ T("feature.hdr_display.key_feature_1", "HDR10 output support (10-bit) with upgraded HDR buffers (16-Bit), and fully unclamped rendering pipeline for true HDR values."),
				T("feature.hdr_display.key_feature_2", "HDR-aware tonemapping based on Skyrim's ISHDR path (Reinhard/Hejl-Burgess-Dawson), preserving the vanilla look while improving highlight handling on HDR displays."),
				T("feature.hdr_display.key_feature_3", "Configurable paper white and peak brightness.") } };
	};

	struct Settings
	{
		bool enableHDR = false;           // false = vanilla SDR, true = HDR output
		uint hdrPaperWhite = 203;         // Reference white brightness in nits for HDR
		uint hdrPeakNits = 1000;          // Maximum display brightness in nits for HDR
		float hdrUIBrightness = 1.0f;     // UI brightness multiplier for HDR mode
		bool dontShowHDRWarning = false;  // User preference to suppress HDR warning popup
		bool hdrAutoDetected = false;     // Has auto-detection run at least once?
	};

	// SharedData::HDRData.w: menu/scene path for ISHDR; HDRSun uses w>0 to scale sun toward kMenuSunNits (see HDRSun.hlsli).
	static constexpr float kHdrMenuSceneGameplay = 0.f;
	static constexpr float kHdrMenuScenePauseOrMap = 0.58f;
	static constexpr float kHdrMenuSceneMainOrLoading = 1.f;

	static constexpr uint kHdrPeakNitsMin = 400;
	static constexpr uint kHdrPeakNitsMax = 10000;
	// AutoHDR expansion stops looking good past this brightness, so its peak is capped here.
	static constexpr uint kAutoHDRMaxNits = 500;

	Settings settings;
	std::mutex settingsMutex;

	/** @brief Resets HDR settings to defaults, auto-detecting HDR monitor status. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Loads HDR settings from JSON and schedules auto-detection if needed. */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Saves HDR settings to JSON (thread-safe). */
	virtual void SaveSettings(json& o_json) override;
	/** @brief Draws the ImGui settings UI for HDR enable, paper white, peak brightness, and UI brightness. */
	virtual void DrawSettings() override;

	/** @brief Forces bUse64bitsHDRRenderTarget for float16 targets; call right before BSShaderRenderTargets::Create. */
	void PreCreateRenderTargets();
	/** @brief Creates HDR, output, and UI textures, constant buffer, and upgrades LDR render targets. */
	virtual void SetupResources() override;
	/** @brief Releases cached compute shaders and patched blend states. */
	virtual void ClearShaderCache() override;
	/** @brief Installs HDR pipeline hooks when the Upscaling feature is not loaded. */
	virtual void PostPostLoad() override;

	/** @brief Returns the HDR shared data (enable flag, paper white, peak nits, menu scene encoding). */
	float4 GetSharedDataHDR() const;
	/** @brief Updates the HDR constant buffer with current settings and menu state. */
	void UpdateHDRData() const;
	/** @brief Sets the swap chain color space to HDR10 (PQ/BT.2020) or SDR (sRGB) based on settings. */
	void UpdateSwapChainColorSpace() const;
	/** @brief Applies the requested HDR mode and resets per-render UI state before rendering starts. */
	void BeginRenderFrame();
	/** @brief Returns the HDR mode latched for the current rendered frame. */
	bool IsHDREnabledForFrame() const { return hdrEnabledForFrame; }

	/** @brief Redirects kFRAMEBUFFER to the float16 HDR texture so ISHDR can write values above 1.0. */
	void RedirectFramebuffer();
	/** @brief Restores the original kFRAMEBUFFER texture, SRV, and RTV after HDR rendering. */
	void RestoreFramebuffer();
	/**
	 * @brief The texture RedirectFramebuffer puts in kFRAMEBUFFER's place this frame (the float16 HDR texture), or null when it would not
	 * redirect. The render graph's post chain ends in it instead of the back buffer.
	 */
	ID3D11Texture2D* PostChainTarget() const;

	/** @brief Redirects kFRAMEBUFFER.RTV to the UI texture for vanilla UI capture. */
	void SetUIBuffer();

	/**
	 * @brief Before a Bink movie's tiles draw (BSMovie::DrawTiles) with HDR output on: clears the scene and points kFRAMEBUFFER at the
	 * UI texture, so the movie goes through the composite. Nothing with HDR output off. The tile draw's detour calls it, and so does
	 * Bink's render-graph path for the ticks whose draw it withholds.
	 */
	void PrepareMovieDraw();
	/** @brief Clears the UI texture and restores the original kFRAMEBUFFER.RTV. */
	void ClearUIBuffer();
	/** @brief Returns true when HDR deferred compositing is active (composite after Present-hook mods). */
	bool UsesDeferredPresentComposite() const;
	/** @brief Aligns kFRAMEBUFFER.RTV with uiTexture for engine paths when ImGui has already bound the OM. */
	void SyncFramebufferUIRedirect();

	/** @brief Runs the HDR output compute shader to composite scene and UI, then copies to the back buffer. */
	void ApplyHDR();

	/** @brief Snapshots hdrTexture before the menu blur dirties it in place. */
	void SnapshotCleanScene();

	/** @brief Returns true when the snapshot was refreshed this frame; stale means hdrTexture wasn't blurred. */
	bool IsCleanSceneCaptureFresh() const;

	/** @brief Runs the HDR output transform on a clean scene (no UI buffer) and writes into outputTexture.
	 *  @param sceneSRV The clean HDR scene SRV.
	 *  @param sdrPreview If true, applies SDR preview transform instead of HDR output.
	 *  @return The composed output texture.
	 */
	ID3D11Texture2D* ComposeCleanCapture(ID3D11ShaderResourceView* sceneSRV, bool sdrPreview);

	/**
	 * @brief Returns a patched blend state with corrected alpha blending for HDR UI compositing.
	 * @param original The original blend state to potentially patch.
	 * @return The patched blend state, or the original if no patch is needed.
	 */
	ID3D11BlendState* GetPatchedAlphaBlendState(ID3D11BlendState* original);

	/**
	 * @brief Whether render target 0 is the separate UI texture, where the UI coverage alpha is accumulated.
	 */
	bool IsUICoverageTargetBound() const;

	/**
	 * @brief Installs swap chain Present vtable hooks and OMSetBlendState detour for HDR pipeline.
	 * @param swapChain The DXGI swap chain to hook.
	 * @param originalPresent Present before other plugins patched its vtable slot.
	 */
	static void InstallSwapChainPresentHooks(IDXGISwapChain* swapChain, std::uintptr_t originalPresent);

	/** @brief Calls what CS's Present hooks lie on: the hooks other plugins set before them, then the swap chain's own Present. */
	static HRESULT WINAPI PresentBelowHooks(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags);
	/**
	 * @brief Handles the swap chain Present call, drawing ImGui overlay and running HDR compositing.
	 * @param swapChain The DXGI swap chain.
	 * @param syncInterval VSync interval.
	 * @param flags Present flags.
	 * @param presentChain The original Present call chain to invoke.
	 * @param frameEnd Ends the frame (the UI stage's commit) and then calls the present it is given. The deferred composite
	 * runs it at its own present, after HDR output, so the output is a step of the UI stage.
	 * @return The HRESULT from the final Present call.
	 */
	HRESULT HandleSwapChainPresent(
		IDXGISwapChain* swapChain,
		UINT syncInterval,
		UINT flags,
		const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>& presentChain,
		const std::function<HRESULT(IDXGISwapChain*, UINT, UINT, const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>&)>& frameEnd);

	/** @brief Returns true while the Present bottom hook is suppressed during deferred compositing. */
	bool IsPresentSuppressed() const { return presentSuppressed; }
	/**
	 * @brief Sets whether the Present bottom hook should be suppressed.
	 * @param value True to suppress, false to allow.
	 */
	void SetPresentSuppressed(bool value) { presentSuppressed = value; }

	/** @brief Releases all HDR textures, constant buffers, and restores LDR render targets. */
	void DestroyResources();

	XM_ALIGNED_STRUCT(16)
	HDRDataCB
	{
		float enableHDR;                 ///< 1.0 = HDR output with PQ, 0.0 = SDR output with gamma
		float paperWhite;                ///< Reference white brightness in nits for HDR
		float peakNits;                  ///< Maximum display brightness in nits for HDR, capped to kAutoHDRMaxNits under AutoHDR
		float pad0;
		float uiBrightness;              ///< HDR UI brightness multiplier
		float isSceneLinear;             ///< 1.0 = Linear Lighting active, scene already linear
		float isMainOrLoadingMenu;        ///< 1.0 = main menu/loading screen active
		float omitUI;                    ///< 1.0 = the scene alone, without the UI texture (a screenshot's clean composite)
		float previewSDR;                ///< 1.0 = emit gamma 2.2 SDR (crop preview) instead of PQ HDR10
		float applyAutoHDR;              ///< 1.0 = expand SDR tonemap output (Effects11 or PP SDR tonemapper + AutoHDR) into HDR
		float pad2;
		float pad3;
	};

	static_assert((sizeof(HDRDataCB) % 16) == 0, "CB size not padded correctly");

	// HDR data CB contents from current settings/game state (previewSDR=0).
	HDRDataCB BuildHDRData() const;

	ConstantBuffer* hdrDataCB = nullptr;

	Texture2D* hdrTexture = nullptr;
	Texture2D* outputTexture = nullptr;
	Texture2D* uiTexture = nullptr;            // Separate UI render target for proper compositing
	Texture2D* cleanSceneCapture = nullptr;    // Pre-blur copy of hdrTexture for clean captures
	uint cleanSceneCaptureFrame = UINT32_MAX;  // frameCount when cleanSceneCapture was last refreshed
	uint movieDrawnFrame = UINT32_MAX;         // frameCount when a Bink movie was last drawn into the UI buffer
	uint sceneClearFrame = UINT32_MAX;         // frameCount whose movie draw asked ApplyHDR to clear hdrTexture (the graph's clear)
	bool uiTextureClean = false;               // uiTexture holds transparent black: cleared, and no redirect drew into it since

	ID3D11ComputeShader* hdrOutputCS = nullptr;
	/** @brief Returns the HDR output compute shader, compiling it on first use. */
	ID3D11ComputeShader* GetHDROutputCS();

	/** @brief Detects whether Windows HDR is currently active on the swap chain's monitor. */
	static bool DetectHDR();
	static bool isHDRMonitor;            // Windows HDR is active (enabled in OS settings)
	static bool isHDRCapableMonitor;     // Monitor supports HDR but Windows HDR may be off
	static bool wasExclusiveFullscreen;  // EFS detected at swapchain creation; incompatible with HDR

	/** @brief Under Wine, the part of the host that keeps HDR away, found by DetectHDR when no HDR display was detected. */
	enum class HostHdr
	{
		kNone,                  // not Wine, not a Linux host, or HDR was detected
		kOutputTakesHdr10,      // the window presents HDR10, but Wine reports no HDR display
		kGamescopeSdr,          // inside gamescope, which does not offer HDR10 (started without --hdr-enabled)
		kWaylandUnreachable,    // Proton's Wayland mode asked for, but Wine draws through X11: it could not reach the compositor
		kX11OnWaylandDesktop,   // Wine draws through XWayland on a Wayland desktop
		kX11Desktop,            // the desktop is an X11 session
		kWaylandNoHdr10,        // Wine draws through Wayland, but the Vulkan surface offers no HDR10
		kUnknown,               // Wine's display server is unknown
	};
	static HostHdr hostHdr;
	static bool hostSnap;                 // Steam runs as a snap, whose sandbox has no link to the Wayland socket
	static std::string hostWaylandSocket;  // the host's Wayland socket, for the snap's WAYLAND_DISPLAY
	/** @brief Finds hostHdr from Wine's environment and the presenter's HDR10 support. Render thread. */
	static void DiagnoseHostHdr();
	/** @brief What to do about hostHdr, in the menu's language. Empty for kNone. */
	static std::string HostHdrMessage();
	bool pendingAutoDetect = false;

	/** @brief Queries the DXGI output for the display's maximum luminance in nits. */
	float GetDisplayMaxLuminance() const;
	/** @brief Re-reads the output's luminance and colour space. Cheap; call when the swap chain
	 *         colour space changes, since the values are only meaningful in an HDR colour space. */
	void RefreshDisplayLuminance() const;
	mutable float cachedDisplayMaxLuminance = 1000.0f;
	/** @brief Whether the OS reported an HDR colour space for the output the swap chain is on. */
	mutable bool cachedDisplayIsHDR = false;
	/** @brief Whether the luminance query succeeded at all. */
	mutable bool cachedDisplayLuminanceValid = false;

	ID3D11RenderTargetView* savedFramebufferRTV = nullptr;  // Original kFRAMEBUFFER.RTV for restoration

	// Saved kFRAMEBUFFER state for HDR redirect (ISHDR writes to hdrTexture instead)
	ID3D11Texture2D* savedFramebufferTexture = nullptr;
	ID3D11ShaderResourceView* savedFramebufferSRV = nullptr;
	bool framebufferRedirected = false;

	/** @brief Upgrades post-tonemapping LDR render targets to R16G16B16A16_FLOAT for HDR values. */
	void UpgradeLDRRenderTargets();
	/** @brief Restores all upgraded render targets to their original format and releases upgraded resources. */
	void RestoreLDRRenderTargets();

	struct SavedRenderTarget
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11RenderTargetView* RTV = nullptr;
		ID3D11ShaderResourceView* SRV = nullptr;
		ID3D11UnorderedAccessView* UAV = nullptr;
	};

	std::vector<std::pair<RE::RENDER_TARGETS::RENDER_TARGET, SavedRenderTarget>> savedLDRTargets;

private:
	/** @brief Render thread, after the frame's adoption point. Wraps the graph textures' adopted versions and makes their views again. */
	void FollowGraphTextures();

	/** @brief Restores hdrTexture after the blurred scene has been composed for presentation. */
	void RestoreCleanScene();

	bool showHDRWarningPopup = false;
	bool pendingHDREnable = false;
	bool hdrEnabledForFrame = false;
	bool presentSuppressed = false;
	struct PatchedBlendState
	{
		winrt::com_ptr<ID3D11BlendState> original;
		winrt::com_ptr<ID3D11BlendState> patched;
	};
	std::unordered_map<ID3D11BlendState*, PatchedBlendState> patchedBlendStateCache;

	HRESULT PresentToSwapChain(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags);
	void DrawImGuiForPresent();
	void RunHDRBeforePresentChain(bool hdrReady);
	HRESULT RunPresentChainWithHDR(
		IDXGISwapChain* swapChain,
		UINT syncInterval,
		UINT flags,
		bool hdrReady,
		const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>& presentChain,
		const std::function<HRESULT(IDXGISwapChain*, UINT, UINT, const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>&)>& frameEnd);

	// Bind scene (t0), UI (t1, may be null), UAV (u0), CB (b0); dispatch the output CS; unbind.
	void DispatchHDROutput(ID3D11ShaderResourceView* sceneSRV, ID3D11ShaderResourceView* uiSRV, ID3D11UnorderedAccessView* uav);

};
