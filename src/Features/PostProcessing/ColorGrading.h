#pragma once
#include "OpenDRT.h"
#include "PostProcessFeature.h"

#include "Buffer.h"
#include "Utils/SceneBlend.h"

#include <atomic>
#include <memory>
#include <unordered_map>
#include <vector>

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

	const std::string outputPath = "SKSE\\Plugins\\CommunityShaders\\PostProcessing\\ColorGrading";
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

	/**
	 * @brief A loaded LUT's mip 0 texels, kept on the CPU. Graph mode makes its own 3D texture from them
	 *        (ORG/ORGColorGrading.cpp), since a D3D11 3D texture cannot be imported into the graph.
	 */
	struct LutVolume
	{
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		uint32_t rowPitch = 0;
		uint32_t slicePitch = 0;
		std::vector<uint8_t> bytes;  // depth slices of slicePitch bytes each
	};

	/** @brief One check of a LUT file and, when the file is new, its decode. A lane runs it (ColorGrading.cpp). */
	struct LutLoad;

	/** @brief One LUT path's last complete load. Render thread. */
	struct CachedLutTexture
	{
		eastl::unique_ptr<Texture3D> texture;     // D3D11 mode only, made from volume
		std::shared_ptr<const LutVolume> volume;  // null when the file is missing or unusable
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		bool from2D = false;
		bool attempted = false;  // a load has finished
		std::string error;
		std::filesystem::path resolvedPath;
		std::filesystem::file_time_type lastWriteTime{};
		uint64_t resourceVersion = 0;
		std::shared_ptr<const LutLoad> pending;  // the load on the lane, if any. The members above stay until it is done
		// What the last load was asked for. Another value asks again.
		uint64_t requestedCheck = 0;
		std::string requestedPackId;
		std::vector<std::string> requestedScenePackIds;
	};

	struct ResolvedDisplayLutSlot
	{
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		float weight = 0.0f;
		int inputColorSpace = 0;
		int outputColorSpace = 0;
		int logMode = 0;
		bool supportsHDR = false;
		uint64_t resourceVersion = 0;
		std::shared_ptr<const LutVolume> volume;
	};

	struct ResolvedFinishingLutSlot
	{
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 0;
		float effectiveWeight = 0.0f;
		uint64_t resourceVersion = 0;
		std::shared_ptr<const LutVolume> volume;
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
	std::unique_ptr<ConstantBuffer> colorCB = nullptr;

	std::unique_ptr<Texture3D> texLUT = nullptr;

	static constexpr int LUTDim = 64;

	bool recompileFlag = true;
	bool saveImagesFlag = false;
	winrt::com_ptr<ID3D11VertexShader> colorgradingVS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> colorgradingPS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> lutgenCS = nullptr;

	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	/** @brief Drop in-memory PS/CS and recompile for the current tonemapper; keeps disk cache. */
	void ReloadActiveShaders();
	void ReleaseActiveShaders();
	void CompileShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	/// Adds the file behind each Display Transform and Finishing LUT, keyed by its place in a preset's LUTs folder.
	/// A LUT that has no file, or sits outside the LUTs folders, is left out.
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const override;
	virtual void ApplyContextualDefaults(json&) const override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;
	/// @brief Refreshes the active shaders if needed and checks whether grading can run.
	bool PrepareDraw();
	/// @brief Updates grading constants and regenerates the LUT when its inputs change.
	void UpdateConstantsAndLUT();
	/// @brief Runs requested diagnostic captures after the graded output is ready.
	void FinishDraw(const Texture2D& colorOutput);
	void UpdateColorSpaceTransforms(bool hdrEnabled = false);

	/**
	 * @brief This frame's constants: the settings, the game's ImageSpace values and HDR Display's, with the colour space
	 * matrices brought up to date. Shared by the D3D11 draw and the ORG chain.
	 */
	ColorCB BuildConstants();

	/** @brief The TONEMAP_FUNC the shaders are built with for the current tonemapper (OpenDRT's when it is on). */
	std::string_view TonemapFunctionName() const { return TonemapFunctionName(TonemapId()); }
	/** @brief The selected tonemapper as a number: 0 for OpenDRT, else its place in the list plus one. */
	std::uint32_t TonemapId() const { return settings.useOpenDrt ? 0u : static_cast<std::uint32_t>(tonemapperType) + 1u; }
	/** @brief The shader function of a TonemapId. */
	static std::string_view TonemapFunctionName(std::uint32_t a_id);

	/**
	 * @brief True when HDR Display is on, tonemapping is enabled, the active tonemapper is
	 *        SDR-only (not OpenDRT / not supportsHDR), and the user enabled AutoHDR.
	 */
	bool WantsAutoHDR() const;

	void OutputTextures(const Texture2D& colorOutput);

	// Debug: tonemapping curve via GPU evaluation
	static constexpr int CurveSamples = 256;
	static constexpr float CurveMaxInput = 4.f;
	eastl::unique_ptr<Texture2D> texCurveInput = nullptr;   // 256x1 RGBA16F ramp (0-4 linear)
	eastl::unique_ptr<Texture2D> texCurveOutput = nullptr;  // 256x1 RGBA16F result
	winrt::com_ptr<ID3D11Texture2D> curveStaging = nullptr;
	std::array<float, CurveSamples> curveR = {};
	std::array<float, CurveSamples> curveG = {};
	std::array<float, CurveSamples> curveB = {};
	bool curveReadbackRequested = false;
	int64_t curveReadbackRequestFrame = -1;
	bool curveNeedsUpdate = true;
	std::array<char, sizeof(ColorCB)> prevCurveCB = {};
	// Inputs of the last LUT generation, so an unchanged LUT is not regenerated every frame.
	std::array<char, sizeof(ColorCB)> lutKey = {};
	std::array<uint64_t, kMaxExternalLuts * 2> lutExternalVersions = {};
	ID3D11ComputeShader* lutShader = nullptr;
	uint64_t lutGeneration = 0;
	bool lutValid = false;

	std::unordered_map<std::string, CachedLutTexture> lutCache;
	// Shared by every instance: the graph's copies are kept by version, and turning the effect off makes a new instance.
	static inline uint64_t nextLutResourceVersion = 1;
	// Raised when the LUT files may have changed: a rescan, a picked file, loaded settings. Every used LUT's file is then checked again.
	std::atomic<uint64_t> lutCheck{ 1 };
	std::vector<std::string> discoveredLutPaths;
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
	 * @brief Render thread. The LUT's last complete load, and a load on the lane when its file may have changed. Never waits: a LUT asked
	 *        for the first time has no volume until its load is done. Null for an empty path.
	 */
	const CachedLutTexture* EnsureLutLoaded(const std::string& relativePath);
	/** @brief Render thread. Takes a finished load's result, and in D3D11 mode makes its texture. */
	static void AdoptLutLoad(CachedLutTexture& entry, const std::string& name);
	void RefreshDiscoveredLuts();
	void ResolveActiveExternalLuts();
	void DrawDisplayTransformLutSection();
	void DrawFinishingLutSection();
	bool DrawLutFilePicker(const char* popupId, std::string& path, std::string& filter, std::string& pickerError, bool editable);
};
