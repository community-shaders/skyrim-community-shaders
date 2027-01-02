#pragma once

#include "Feature.h"
#include "RenderGraph/Frame/PresentationConfig.h"
#include "Utils/Setting.h"
#include <array>
#include <atomic>
#include <d3d11_4.h>
#include <functional>
#include <winrt/base.h>

/** @brief What the input poll's limiter takes from the render thread. */
struct UpscalingPollPacing
{
	float renderedLimit = 0.0f;  // Upscaling::GetRenderedFrameRateLimit
	// Shown frames per rendered one where the limit is on the shown frames (DLSS-G), for a limit in rendered frames. Else 1.
	std::uint16_t externalLimitFactor = 1;
	bool reflex = false;  // Upscaling::GetEffectiveReflex
};

/** @brief Provides temporal upscaling and frame generation. */
struct Upscaling : Feature
{
private:
	static constexpr std::string_view MOD_ID = "156952";

public:
	/** @brief Binds the settings that raise frame revision events. */
	Upscaling();

	// Feature interface
	virtual inline std::string GetName() override { return "Upscaling"; }
	virtual std::string GetDisplayName() override { return T("feature.upscaling.name", "Upscaling"); }
	virtual inline std::string GetShortName() override { return "Upscaling"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline bool IsCore() const override { return false; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.upscaling.description", "Advanced upscaling technologies for improved performance"),
			{ T("feature.upscaling.key_feature_1", "DLSS (Deep Learning Super Sampling) support"),
				T("feature.upscaling.key_feature_2", "FSR (FidelityFX Super Resolution) support"),
				T("feature.upscaling.key_feature_5", "XeSS (Xe Super Sampling) support"),
				T("feature.upscaling.key_feature_3", "TAA (Temporal Anti-Aliasing) support"),
				T("feature.upscaling.key_feature_4", "FSR and DLSS frame generation support") } };
	};

	float2 jitter = { 0, 0 };

	enum class UpscaleMethod
	{
		kNONE,
		kTAA,
		kFSR,
		kDLSS,
		kXeSS,
	};

	enum class FrameGenMethod
	{
		kFSR,
		kDLSSG,
	};

	struct Settings
	{
		// The method and the quality reach the frames through Vars::UpscalerOptionsVar, frame generation through Vars::PresentationConfig.
		uint upscaleMethod = (uint)UpscaleMethod::kFSR;
		uint upscaleMethodNoDLSS = (uint)UpscaleMethod::kFSR;
		uint qualityMode = 1;
		float sharpnessFSR = 0.0f;
		// RCAS after DLSS adds a pass and a display-size texture, so it is a frame revision event of its own.
		CS::Setting<bool> sharpnessEnabledDLSS = false;
		float sharpnessDLSS = 0.0f;
		// The DLSS model: 0 the default for the GPU and the quality mode, then presets J, K, L and M.
		uint presetDLSS = 0;
		bool reflexLowLatencyMode = false;
		bool reflexLowLatencyBoost = false;
		// Reflex paces from its own frame timing, or from the PCL markers with this on.
		bool reflexUseMarkersToOptimize = false;
		// A cap of any rate through Reflex's limiter, beside frameRateLimitDivisor's fractions of the refresh rate.
		bool reflexUseFPSLimit = false;
		float reflexFPSLimit = 60.0f;
		bool frameGeneration = false;
		uint frameGenMethod = (uint)FrameGenMethod::kDLSSG;
		uint frameGenMultiplier = 2;
		bool dlssgDynamic = false;
		bool hardwareDefaultsApplied = false;

		bool vsync = false;
		// Zero disables the cap; positive values divide the monitor refresh rate.
		int frameRateLimitDivisor = 0;
		// A cap a little under the refresh rate (BelowRefresh), for displays with a variable refresh rate.
		bool limitBelowRefresh = false;
	};

	Settings settings;

	struct JitterCB
	{
		float2 jitter;
		float2 pad0;
	};

	// Runtime state
	bool hardwareKnown = false;  // SetupResources ran: Streamline says what the adapter supports

	static void NotifyWindowModifying(bool a_modifying);  // WM_ENTERSIZEMOVE / WM_EXITSIZEMOVE

	/**
	* @brief Whether frame generation, the PCL markers and HDR's composite are suspended: the window is minimized, unfocused,
	* or being sized or moved. LatchWindowState's answer for the frame.
	*/
	static bool IsWindowUnusable();

	/**
	* @brief Whether the upscaler and TAA skip this frame: the window is minimized or being sized or moved. An unfocused window is
	* still on screen, and its frame renders at the upscaler's size, so it needs the upscaler. Latched as IsWindowUnusable is.
	*/
	static bool IsUpscalerSuspended();

	/**
	* @brief Whether the current frame draws the world, so its world renders at the render size and is upscaled. A frame that does
	* not (a menu over the world, the main menu) draws at the display size.
	*/
	static bool FrameRendersWorld();

	/** @brief Reads the window state for the frame that begins now (Renderer::Begin), so that every reader in it agrees. */
	static void LatchWindowState();

	static inline std::atomic<bool> s_windowUnfocused{ false };
	static inline std::atomic<bool> s_windowModifying{ false };
	static inline std::atomic<bool> s_windowUnusableLatched{ false };
	static inline std::atomic<bool> s_upscalerSuspendedLatched{ false };

	// Timing and scaling
	double refreshRate = 0.0;
	float2 resolutionScale = { 1.0f, 1.0f };

	bool IsUpscalingActive() const;

	// Feature interface overrides
	virtual void DrawSettings() override;
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void DataLoaded() override;

	/** @brief What the feature decided and from what, for a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	/** @brief The same for frame generation: the method wanted, the frame's, and the swap chain it waits for. */
	std::string DescribeFrameGeneration() const;
	virtual void PostPostLoad() override;
	virtual void SetupResources() override;
	/** @brief Asks for frame generation's presentation once HDR Display has written the colour space. */
	virtual void PostSetupResources() override;

	/** @brief The method the settings choose, after falling back for missing SDK support. What the next frame revision carries. */
	UpscaleMethod GetUpscaleMethod() const;
	FrameGenMethod GetFrameGenMethod() const;

	/** @brief Render thread. The method this frame runs: the adopted revision's, so it switches in with the textures and builds made for it. */
	UpscaleMethod FrameUpscaleMethod() const;
	/** @brief Render thread. The quality mode this frame runs, chosen as FrameUpscaleMethod is. */
	uint FrameQualityMode() const;

	/** @brief Picks the vendor's upscaler for settings that never had the choice made. Does nothing until the adapter is known. */
	void ApplyHardwareDefaults();

	void ConfigureTAA();
	/** @brief The frame's render size and upscaler jitter. a_jitter comes in as the TAA jitter and leaves as the frame's. */
	void ConfigureUpscaling(std::array<float, 2>& a_jitter);
	/** @brief Queues the frame's evaluate. False when the upscaler skips the frame. Render thread. */
	bool Upscale();
	/** @brief The method whose swap chain the frame presents into. None while a new swap chain is on its way. Any thread. */
	FrameGen::Method FrameGenerationMethod() const;
	bool IsFrameGenerationActive() const { return FrameGenerationMethod() != FrameGen::Method::kNone; }

	/** @brief DLSS-G generates (a_dlssg) and reports that vertical sync is not usable meanwhile (SL-VSYNC-011): the setting is ignored. */
	[[nodiscard]] static bool IsVsyncForcedOff(bool a_dlssg);
	/** @brief IsVsyncForcedOff with the frame generation that runs now. */
	[[nodiscard]] bool IsVsyncForcedOff() const;
	/** @brief The vertical sync presents have now: the setting, unless it is forced off. */
	[[nodiscard]] bool EffectiveVsync() const { return settings.vsync && !IsVsyncForcedOff(); }

	/** @brief Returns the Reflex state required by the active frame generator. */
	[[nodiscard]] bool GetEffectiveReflex() const;

	/// Lowest frame-rate target the divisor list will offer.
	static constexpr int kMinTargetFps = 30;

	/// Divisors the settings stepper offers at a given refresh rate, "Unlocked" (0) last.
	static std::vector<int> FrameRateDivisorOptions(int a_refresh);
	/// The divisor in force: the saved one if the stepper offers it, else 1. A divisor saved against a faster display must not cap the game.
	static int ResolveFrameRateDivisor(int a_saved, int a_refresh);

	[[nodiscard]] int GetMonitorRefreshRate() const;

	/** @brief Publishes the limiter's values, and asks for the display's refresh rate again once a second. Render thread, at every present. */
	void PublishPacing();
	/** @brief The values the last present published. Any thread. */
	[[nodiscard]] UpscalingPollPacing PublishedPacing() const { return pollPacing.load(std::memory_order_acquire); }
	static constexpr float kMinReflexFps = 20.0f, kMaxReflexFps = 240.0f;
	/** @brief The cap on shown frames, generated ones included: the tighter of the Frame Rate setting and the Reflex cap
	 * (reflexUseFPSLimit). Zero when uncapped. */
	[[nodiscard]] double GetTargetFrameRate() const;
	/** @brief The cap limitBelowRefresh sets: 116 at 120 Hz, 138 at 144 Hz, 224 at 240 Hz. A frame that comes earlier than the display can
	 * refresh again waits for it or tears, and the margin keeps uneven frames from doing that. */
	[[nodiscard]] static double BelowRefresh(double a_refresh) { return a_refresh - a_refresh * a_refresh / 3600.0; }
	/** @brief The Frame Rate setting's cap alone, or the refresh rate under vertical sync. Zero when uncapped. */
	[[nodiscard]] double GetFrameRateSettingLimit() const;
	/** @brief Returns the rendered-frame cap after accounting for fixed frame generation. */
	[[nodiscard]] double GetRenderedFrameRateLimit() const;
	/** @brief The frameGenMultiplier setting, within what the GPU can do. */
	[[nodiscard]] uint32_t GetFixedDLSSGMultiplier() const;
	/** @brief Shown frames per rendered frame, for a limiter: 1 while the presents carry no interpolation inputs (menus, load screens). */
	[[nodiscard]] uint32_t GetFrameGenerationFactor() const;
	/** @brief Before each present: notes whether it carries interpolation inputs. Gives DLSS-G its passthrough tags where it does not. */
	void NotePresentInputs();

	void PostDisplay();
	/** @brief The frame's jitter in UV of its render-size textures, as the depth upscale takes it off. Zero when the frame is not
	 * upscaled. Render thread. */
	[[nodiscard]] float2 RenderJitterUv() const;

	/** @brief The refresh rate of the display a_window is on, or 0 when Windows gives none. */
	static double GetRefreshRate(HWND a_window);

	/**
	 * @brief Runs a_effects, the world's end-of-frame effects, with the upscaler before them and the scene's copies after.
	 * CS's own post chain calls it. Render thread.
	 */
	static void AroundEndOfFrame(const std::function<void()>& a_effects);

private:
	void BeginRenderFrame();
	/** @brief The method the settings choose, none when the GPU has none. */
	FrameGen::Method WantedFrameGeneration() const;
	/** @brief Tells the swap chain's owner which frame generation and vsync it is to be made for. Render thread. */
	void WantPresentation();
	/** @brief Hands the frame's depth, motion vectors and hudless colour to the frame generation that runs. */
	void PrepareFrameGeneration();

	// Whether the last present carried interpolation inputs.
	std::atomic<bool> presentHasInputs{ false };
	std::atomic<UpscalingPollPacing> pollPacing{};
	static_assert(std::atomic<UpscalingPollPacing>::is_always_lock_free);
	// The display's refresh rate as last read, 0 before the first read.
	std::atomic<int> displayRefreshHz{ 0 };

	struct Main_UpdateJitter
	{
		static void thunk(RE::BSGraphics::State* a_state);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
