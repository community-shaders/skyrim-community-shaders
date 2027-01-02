#pragma once

#include "Feature.h"

#include <DirectXMath.h>
#include <dxgi.h>
#include <mutex>
#include <optional>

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

	/** @brief Sets bUse64bitsHDRRenderTarget for float16 targets while HDR is on; call right before BSShaderRenderTargets::Create. */
	void PreCreateRenderTargets();
	/** @brief Declares the textures and the render graph's composite. */
	virtual void SetupResources() override;
	/** @brief Installs HDR pipeline hooks when the Upscaling feature is not loaded. */
	virtual void PostPostLoad() override;

	/** @brief Returns the HDR shared data (enable flag, paper white, peak nits, menu scene encoding). */
	float4 GetSharedDataHDR() const;
	/** @brief Adopts the HDR mode of the frame's revision, before rendering starts. */
	void BeginRenderFrame();
	/** @brief Whether the adopted revision's frame is HDR. Render thread. */
	bool IsHDREnabledForFrame() const;

	/** @brief Before a Bink movie's tiles draw: with HDR on, leaves the scene out of the composite, since the movie draws into the UI texture. */
	void PrepareMovieDraw();
	/** @brief Returns true when HDR deferred compositing is active (composite after Present-hook mods). */
	bool UsesDeferredPresentComposite() const;

	/** @brief Composes scene and UI on the render graph, into the back buffer. */
	void ApplyHDR();

#include "HDRDisplay/HDROutputConstants.hlsli"

	/** @brief The composite's constants for this frame. */
	HDROutputConstants FrameHDRData();

	uint movieDrawnFrame = UINT32_MAX;  // frameCount when a Bink movie was last drawn into the UI buffer

	/** @brief Detects whether Windows HDR is currently active on the swap chain's monitor. */
	static bool DetectHDR();
	static bool isHDRMonitor;         // Windows HDR is active (enabled in OS settings)
	static bool isHDRCapableMonitor;  // Monitor supports HDR but Windows HDR may be off

	/** @brief Under Wine, the part of the host that keeps HDR away. */
	enum class HostHdr
	{
		kNone,                 // not Wine, not a Linux host, or HDR was detected
		kOutputTakesHdr10,     // the window presents HDR10, but Wine reports no HDR display
		kGamescopeSdr,         // gamescope started without --hdr-enabled
		kWaylandUnreachable,   // Proton's Wayland mode asked for, but Wine draws through X11: it could not reach the compositor
		kX11OnWaylandDesktop,  // Wine draws through XWayland on a Wayland desktop
		kX11Desktop,
		kWaylandNoHdr10,  // Wine draws through Wayland, but the Vulkan surface offers no HDR10
		kUnknown,
	};
	static HostHdr hostHdr;
	static bool hostSnap;                  // Steam runs as a snap, whose sandbox has no link to the Wayland socket
	static std::string hostWaylandSocket;  // the host's Wayland socket, for the snap's WAYLAND_DISPLAY
	/** @brief Render thread. */
	static void DiagnoseHostHdr();
	/** @brief What to do about hostHdr. Empty for kNone. */
	static std::string HostHdrMessage();
	bool pendingAutoDetect = false;

	/** @brief Re-reads the output's luminance and colour space, when the frame's HDR state changes. */
	void RefreshDisplayLuminance() const;
	mutable float cachedDisplayMaxLuminance = 1000.0f;
	mutable bool cachedDisplayIsHDR = false;
	mutable bool cachedDisplayLuminanceValid = false;

private:
	bool showHDRWarningPopup = false;
	// HDR at the first PreCreateRenderTargets, which gave the main target its format for the session.
	std::optional<bool> startedWithHdr;
};
