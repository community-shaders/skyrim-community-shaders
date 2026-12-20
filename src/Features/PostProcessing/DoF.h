#pragma once

#include "BokehResources.h"
#include "Buffer.h"
#include "PostProcessFeature.h"
#include "Utils/Setting.h"

#include <array>
#include <chrono>

struct DoF : public PostProcessFeature
{
	DoF();

	virtual inline std::string GetType() const override { return "Depth of Field"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.do_f.name", "Depth of Field"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.do_f.description", "Depth of Field, based on CinematicDOF by Frans Bouma."); }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct Settings
	{
		bool AutoFocus = true;
		float TransitionSpeed = 0.5f;
		float2 FocusCoord = float2(0.5f, 0.5f);
		float ManualFocusPlane = 0.4f;
		float FocalLength = 50.0f;
		float FNumber = 5.6f;
		float SensorWidthMM = 36.0f;
		float FarPlaneMaxBlur = 1.0f;
		float NearPlaneMaxBlur = 0.2f;
		// These four set the render graph's pass list, so they are frame variables (CS::Setting).
		CS::Setting<bool> UseAdaptiveGather = true;
		CS::Setting<int> GatherQuality = 0;
		CS::Setting<int> BokehMode = 0;
		int BokehBladeCount = 6;
		float BokehBladeRoundness = 1.0f;
		float BlurQuality = 7.0f;
		float NearFarDistanceCompensation = 1.0f;
		float BokehBusyFactor = 0.5f;
		float HighlightBoost = 0.0f;
		float PostBlurSmoothing = 0.0f;
		float PetzvalStrength = 0.0f;
		CS::Setting<int> HighlightShape = 0;
		float HighlightShapeRotationAngle = 0.0f;
		// Max blur disc radius, as a fraction of the screen width.
		float MaxNearCoCRadius = 0.025f;
		float MaxFarCoCRadius = 0.025f;
		// Read adopted by Post Processing's capture on the game thread (the focus target search).
		CS::Setting<bool> targetFocus = false;
		float targetFocusFocalLength = 50.0f;
		CS::Setting<bool> consoleSelection = true;
	} settings;

	struct alignas(16) DoFCB
	{
		float TransitionSpeed;
		float2 FocusCoord;
		float ManualFocusPlane;
		float FocalLength;
		float FNumber;
		float FarPlaneMaxBlur;
		float NearPlaneMaxBlur;
		float BlurQuality;
		float NearFarDistanceCompensation;
		float BokehBusyFactor;
		float HighlightBoost;
		float PostBlurSmoothing;
		uint HighlightShape;
		float HighlightShapeRotationAngle;
		float PetzvalStrength;
		uint AutoFocus;
		float MaxNearCoCRadius;
		float MaxFarCoCRadius;
		uint TileDilateRadius;
		// packs as HLSL `uint2 CoCTileDim; uint2 HalfResDim;`
		uint CoCTileDimX;
		uint CoCTileDimY;
		uint HalfResDimX;
		uint HalfResDimY;
		uint BokehMode;
		float CustomShapeRadiusScale;
		float BokehMaxRadius;
		float NearMaxReachPx;
		uint BokehBladeCount;
		float BokehBladeRoundness;
		float ProceduralBokehAreaScale;
		float SensorWidthMM;
	};
	static_assert(sizeof(DoFCB) == 128, "DoFCB must match the cbuffer layout in dof.cs.hlsl");

	eastl::unique_ptr<ConstantBuffer> dofCB = nullptr;
	eastl::unique_ptr<StructuredBuffer> proceduralBokehSamples = nullptr;
	int cachedBokehBladeCount = -1;
	float cachedBokehBladeRoundness = -1.0f;
	float proceduralBokehMaxRadius = 1.0f;
	float proceduralBokehAreaScale = 1.0f;

	/** @brief Creates the working textures on first use; false while creation is failing. */
	bool EnsureTextures();
	void ReleaseTextures();
	uint32_t idleFrames = 0;
	uint32_t textureFailFrame = 0u - kTextureRetryFrames;
	static constexpr uint32_t kIdleReleaseFrames = 600;
	static constexpr uint32_t kTextureRetryFrames = 300;

	eastl::unique_ptr<Texture2D> texPreBlurred = nullptr;
	eastl::unique_ptr<Texture2D> texFarBlurred = nullptr;
	eastl::unique_ptr<Texture2D> texNearBlurred = nullptr;
	eastl::unique_ptr<Texture2D> texBlurredFiltered = nullptr;
	eastl::unique_ptr<Texture2D> texPostSmooth = nullptr;
	eastl::unique_ptr<Texture2D> texPostSmooth2 = nullptr;
	eastl::unique_ptr<Texture2D> texFocus = nullptr;
	eastl::unique_ptr<Texture2D> texPreFocus = nullptr;
	eastl::unique_ptr<Texture2D> texCoC = nullptr;
	eastl::unique_ptr<Texture2D> texCoCHalf = nullptr;
	eastl::unique_ptr<Texture2D> texCoCTile = nullptr;
	eastl::unique_ptr<Texture2D> texCoCTileTmp = nullptr;
	eastl::unique_ptr<Texture2D> texCoCTileDilated = nullptr;
	// Quarter/eighth/sixteenth-resolution gather inputs. Color and signed CoC stay separate because
	// the scene color target format is not guaranteed to have an alpha channel.
	std::array<eastl::unique_ptr<Texture2D>, 3> texGatherColor = {};
	std::array<eastl::unique_ptr<Texture2D>, 3> texGatherCoC = {};
	// Bokeh shapes are provided by PostProcessing::bokehResources (shared with LensFlare)

	winrt::com_ptr<ID3D11ComputeShader> UpdateFocusCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> CalculateCoCCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> CoCTileFlattenCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> CoCTileDilateHCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> CoCTileDilateVCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> DownsampleCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> DownsampleLegacyCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> ReduceColorCoCCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> ReduceColorCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> FarBlurCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> NearBlurCS = nullptr;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 2> FarGatherCS = {};
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 2> NearGatherCS = {};
	winrt::com_ptr<ID3D11ComputeShader> GatherPostfilterCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> CombinerCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> PostSmoothing1CS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> PostSmoothing2AndFocusingCS = nullptr;

	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void ReleaseIdleResources() override;
	void CompileComputeShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void Draw(TextureInfo&) override;
	void UpdateProceduralBokehSamples(int bladeCount, float bladeRoundness, bool force = false);

	/// Resolved, smoothed GPU focus in kilometres, only valid on the published frame.
	ID3D11Texture2D* GetFocusTexture(unsigned frame) const { return frame == focusFrame && texFocus ? texFocus->resource.get() : nullptr; }
	unsigned focusFrame = ~0u;

	// C4324: the aligned constants pad the struct.
#pragma warning(push)
#pragma warning(disable: 4324)
	/** @brief One frame of DoF as both paths draw it (PrepareFrame). */
	struct Frame
	{
		bool run = false;             // false: the image stays as it is this frame (Target Focus without a target)
		bool postSmoothing = false;   // the two post smoothing passes run
		bool adaptiveGather = false;  // the setting, or a Cinematic Camera lens; the D3D11 path also needs its shaders ready
		bool cameraLens = false;      // a Cinematic Camera lens: the D3D11 path skips the frame rather than fall back
		size_t gatherQuality = 0;     // 0: four rings, 1: five
		int customShapeIndex = 0;     // the custom aperture, when constants.BokehMode is 1
		DoFCB constants{};
	};
#pragma warning(pop)

	/**
	 * @brief This frame's lens, focus and bokeh: the Cinematic Camera or the settings, the focus target, the procedural sample table
	 * brought up to date, and the constants for an a_width x a_height image. It resolves the focus target, so call it once a frame.
	 */
	Frame PrepareFrame(float a_width, float a_height);

	/** @brief a_frame's gather sample table: the custom shape's or the procedural one, as the D3D11 buffers hold them. */
	const std::array<BokehResources::ShapeSample, BokehResources::GATHER_SAMPLE_COUNT>& BokehSamples(const Frame& a_frame) const;

	// The procedural table as last built: the ORG path reads it from the CPU.
	std::array<BokehResources::ShapeSample, BokehResources::GATHER_SAMPLE_COUNT> proceduralSamples{};

	float debugDistance = 0.0f;
	float debugFocusPlane = 0.0f;
	uint currentRef = 0;

private:
	/** @brief The D3D11 passes' shared per-frame state, defined in DoF.cpp. */
	struct DrawPass;
	/** @brief Updates the smoothed focus and keeps it for the next frame. */
	void DrawUpdateFocus(DrawPass& a_pass);
	/** @brief Computes the full-resolution circle of confusion. */
	void DrawCalculateCoC(DrawPass& a_pass);
	/** @brief Downsamples colour and CoC to half resolution. */
	void DrawDownsample(DrawPass& a_pass);
	/** @brief Builds the colour and CoC pyramid for the adaptive gather. */
	void DrawGatherReduce(DrawPass& a_pass);
	/** @brief Flattens CoC into tiles and dilates them. */
	void DrawCoCTiles(DrawPass& a_pass);
	/** @brief Runs the far and near blur or gather passes. */
	void DrawGather(DrawPass& a_pass);
	/** @brief Median-filters both blurred layers. */
	void DrawGatherPostfilter(DrawPass& a_pass);
	/** @brief Combines the sharp and blurred layers. */
	void DrawCombiner(DrawPass& a_pass);
	/** @brief Runs the two post smoothing passes when they are on. */
	void DrawPostSmoothing(DrawPass& a_pass);

	bool EnsurePostSmoothingTargets(const D3D11_TEXTURE2D_DESC& colorDesc);
	// A failed creation turns the smoothing off for the session: it is not retried.
	bool postSmoothingFailed = false;
};
