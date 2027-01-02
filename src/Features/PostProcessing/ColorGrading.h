#pragma once
#include "OpenDRT.h"
#include "PostProcessFeature.h"

#include "Utils/FileLane.h"
#include "Utils/SceneBlend.h"

#include <atomic>
#include <memory>
#include <unordered_map>
#include <vector>

namespace GraphResources
{
	class Texture3D;
}

struct ColorGrading : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Color Grading and Tone Mapping"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.color_grading.name", "Color Grading and Tone Mapping"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.color_grading.description", "Color grading operations and multiple tone mapping options."); }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	template <size_t N, typename T>
	constexpr auto make_array(T value) -> std::array<T, N>
	{
		std::array<T, N> a{};
		for (auto& x : a)
			x = value;
		return a;
	}

	static constexpr int kMaxExternalLuts = 4;

	enum class DisplayLutLogMode : int
	{
		None = 0,
		ACEScct = 1,
		ARRIlogC4 = 2,
		SonySLog3 = 3
	};

	struct DisplayTransformLutState
	{
		bool enabled = false;
		std::string path;
		int inputColorSpace = 0;   // Index into getAvailableColorSpaces()
		int outputColorSpace = 0;  // Index into getAvailableColorSpaces()
		int logMode = 0;           // DisplayLutLogMode
		bool supportsHDR = false;
	};

	struct FinishingLutState
	{
		bool enabled = false;
		std::string path;
		float strength = 1.0f;
	};

	/** @brief What one check of a LUT file found, and its texels when it is new. */
	struct LutLoad;

	/** @brief One LUT path's last complete load. */
	struct CachedLutTexture
	{
		std::shared_ptr<GraphResources::Texture3D> texture;  // null when the file is missing or unusable
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		bool from2D = false;
		bool attempted = false;  // a load has finished
		std::string error;
		std::filesystem::path resolvedPath;
		std::filesystem::file_time_type lastWriteTime{};
		uint64_t resourceVersion = 0;
		Util::FileRead<LutLoad> pending;  // the members above stay until it is done
		// What the last load was asked for.
		uint64_t requestedCheck = 0;
		std::chrono::steady_clock::time_point nextFileCheck{};
		std::string requestedPackId;
		std::vector<std::string> requestedScenePackIds;
	};

	struct ResolvedDisplayLutSlot
	{
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		float weight = 0.0f;
		int inputColorSpace = 0;
		int outputColorSpace = 0;
		int logMode = 0;
		bool supportsHDR = false;
		uint64_t resourceVersion = 0;
		std::shared_ptr<GraphResources::Texture3D> texture;
	};

	struct ResolvedFinishingLutSlot
	{
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		float effectiveWeight = 0.0f;
		uint64_t resourceVersion = 0;
		std::shared_ptr<GraphResources::Texture3D> texture;
	};

	struct alignas(16) DisplayTransformLutSlotCB
	{
		float4 inputMatrix[3];
		float4 outputMatrix[3];
		float4 dimsAndWeight;
		uint logMode;
		uint supportsHDR;
		uint pad[2];
	};

	struct alignas(16) FinishingLutSlotCB
	{
		float4 dimsAndWeight;
	};

	struct Settings
	{
		bool skipLDR = false;
		bool skipLUT = false;

		// ASC CDL
		float4 slope = { 1.f, 1.f, 1.f, 0.f };
		float4 power = { 1.f, 1.f, 1.f, 0.f };
		float4 cdlOffset = { 0.f, 0.f, 0.f, 0.f };

		// Lift Gamma Gain
		float4 lift = { 0.f, 0.f, 0.f, 0.f };
		float4 gamma = { 0.f, 0.f, 0.f, 0.f };
		float4 gain = { 1.f, 1.f, 1.f, 1.f };

		// Input/Output Gamma
		float4 inOutGamma = { 1.f, 1.f, 1.f, 1.f };

		// OKLCH
		float4 oklchSaturation = { 1.f, 1.f, 0.f, 0.f };
		std::array<float4, 7> oklchColorMixer = {
			float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
			float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
			float4{ 0.f, 1.f, 0.f, 0.f }
		};

		// Contrast
		float4 contrast = { 1.f, 1.f, 1.f, 0.f };
		float4 pivot = { 0.18f, 0.18f, 0.18f, 0.f };

		// Exposure/Temperature/Tint
		float4 exposureTemperatureTint = { 1.f, 65.f, 0.f, 0.f };

		// Shadows/Midtones/Highlights
		float4 shadowsGain = { 1.f, 1.f, 1.f, 0.f };
		float4 midtonesGain = { 1.f, 1.f, 1.f, 0.f };
		float4 highlightsGain = { 1.f, 1.f, 1.f, 0.f };
		float4 shadowsHighlightsRange = { 0.f, 0.3f, 0.55f, 1.f };

		// SMH color offsets
		float4 shadowsOffset = { 0.f, 0.f, 0.f, 0.f };
		float4 midtonesOffset = { 0.f, 0.f, 0.f, 0.f };
		float4 highlightsOffset = { 0.f, 0.f, 0.f, 0.f };

		bool useOpenDrt = false;
		std::string currentTonemapper = "GT7";
		std::array<float4, 2> tonemapParams = { float4{ 1.f, 1e-4f, 0.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f } };
		float3 gameCinematicBlend = { 0.f, 0.f, 0.f };
		float gameFadeBlend = 1.0f;
		float gameTintBlend = 0.f;
		bool useLog = true;
		uint logType = 0;
		bool invertLog = true;
		bool enableTonemap = true;
		/// When HDR Display is on and the selected tonemapper is SDR-only, expand via Pumbo AutoHDR.
		bool enableAutoHDR = true;
		int processColorSpace = 5;

		SceneBlend displayTransformLut;
		SceneBlend finishingLut;

		OpenDRTSettings odrtConfig;
	} settings;

	// Computed matrices (not serialized)
	std::array<float3, 3> inputToWorkingMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> workingToTonemapMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> tonemapToOutputMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> workingToXYZMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> xyzToWorkingMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };

	int tonemapperType = 10;

	enum class LogType : uint32_t
	{
		ACEScct = 1 << 0,
		ARRIlogC4 = 1 << 1,
		SonySLog3 = 1 << 2,
		Invert = 1 << 3
	};

	struct alignas(16) ColorCB
	{
		float4 asccdl[3];
		float4 liftgammagain[3];  // lift，gamma，gain
		float4 inOutGamma;        // .z = input gamma, .w = output gamma
		float4 oklchSaturation;
		float4 oklchColorMixer[7];
		float4 contrast;
		float4 pivot;
		float4 exposureTemperatureTint;
		float4 shadows;
		float4 midtones;
		float4 highlights;
		float4 shadowsHighlightsRange;  // shadowBegin, shadowEnd, highlightBegin, highlightEnd

		float4 tonemapParams[2];
		float4 inputToWorking[3];    // sRGB → working color space
		float4 workingToTonemap[3];  // working → tonemapper native space
		float4 tonemapToOutput[3];   // tonemapper native → output space

		float4 workingToXYZ[3];  // working → CIE XYZ (for white balance)
		float4 xyzToWorking[3];  // CIE XYZ → working (for white balance)

		float4 workingWhitePoint;  // .xy = native white chromaticity of working space

		float4 shadowsOffset;  // SMH color offsets
		float4 midtonesOffset;
		float4 highlightsOffset;

		// game value
		float4 cinematic;  // saturation, brightness, contrast
		float4 fade;       // color
		float4 tint;       // color

		uint logType;
		uint skipLDR;
		uint skipLUT;
		uint enableTonemap;
		uint enableColorSpaceTransform;
		uint enableHDR;           // HDR display is enabled (auto-set from HDR feature)
		float hdrPeakNits;        // Maximum display brightness in nits for HDR
		float hdrPaperWhiteNits;  // Reference white brightness in nits for HDR

		OpenDRTSettings odrtConfig;

		float builtinGradingWeight;
		uint displayLutCount;
		float finishingIdentityWeight;
		uint finishingLutCount;
		DisplayTransformLutSlotCB displayLuts[kMaxExternalLuts];
		FinishingLutSlotCB finishingLuts[kMaxExternalLuts];
	};
	static_assert(sizeof(ColorCB) == 1648 && offsetof(ColorCB, finishingLuts) == 1584, "ColorGrading/Apply.hlsli's ColorConstants has this layout");

	static constexpr int LUTDim = 64;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	/// Adds the file behind each Display Transform and Finishing LUT, keyed by its place in a preset's LUTs folder.
	/// A LUT that has no file, or sits outside the LUTs folders, is left out.
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const override;
	virtual void ApplyContextualDefaults(json&) const override;

	virtual void DrawSettings() override;

	void UpdateColorSpaceTransforms(bool hdrEnabled = false);

	/** @brief This frame's constants, with the colour space matrices brought up to date. */
	ColorCB BuildConstants();

	/** @brief 0 for OpenDRT, else the tonemapper's place in the list plus one. */
	std::uint32_t TonemapId() const { return settings.useOpenDrt ? 0u : static_cast<std::uint32_t>(tonemapperType) + 1u; }
	/** @brief TONEMAP_FUNC for a TonemapId. */
	static std::string_view TonemapFunctionName(std::uint32_t a_id);

	/**
	 * @brief True when HDR Display is on, tonemapping is enabled, the active tonemapper is
	 *        SDR-only (not OpenDRT / not supportsHDR), and the user enabled AutoHDR.
	 */
	bool WantsAutoHDR() const;

	// Debug: tonemapping curve via GPU evaluation
	static constexpr int CurveSamples = 256;
	static constexpr float CurveMaxInput = 4.f;
	std::array<float, CurveSamples> curveR = {};
	std::array<float, CurveSamples> curveG = {};
	std::array<float, CurveSamples> curveB = {};
	int64_t curvePreviewFrame = -2;  // the last frame the menu drew the open preview
	std::unordered_map<std::string, CachedLutTexture> lutCache;
	// Shared by every instance: a build names its LUTs by version, and PostProcessing::SetupResources makes new instances.
	static inline uint64_t nextLutResourceVersion = 1;
	// Raised by a rescan, a picked file and a whole load of the settings. Every used LUT's file is then checked again.
	std::atomic<uint64_t> lutCheck{ 1 };
	std::vector<std::string> discoveredLutPaths;
	Util::FileRead<std::vector<std::string>> lutListRead;
	bool lutListDirty = true;
	std::string displayLutFilter;
	std::string finishingLutFilter;
	std::string displayLutPickerError;
	std::string finishingLutPickerError;

	// Resolved active external LUT slots for the current frame.
	float activeBuiltinGradingWeight = 1.0f;
	float activeFinishingIdentityWeight = 1.0f;
	std::vector<ResolvedDisplayLutSlot> activeDisplayLuts;
	std::vector<ResolvedFinishingLutSlot> activeFinishingLuts;

	/**
	* @brief Render thread. The LUT's last complete load. Looks at the file again once a second, off this thread, and loads a changed one. Never waits: a new LUT has no
	* texture until its load is done. Null for an empty path.
	 */
	const CachedLutTexture* EnsureLutLoaded(const std::string& relativePath);
	static void AdoptLutLoad(CachedLutTexture& entry, LutLoad load);
	void RefreshDiscoveredLuts();
	void ResolveActiveExternalLuts();
	void DrawDisplayTransformLutSection();
	void DrawFinishingLutSection();
	bool DrawLutFilePicker(const char* popupId, std::string& path, std::string& filter, std::string& pickerError, bool editable);
};
