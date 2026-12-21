#pragma once

#include "Buffer.h"
#include "PostProcessFeature.h"

#include <array>
#include <optional>
#include <chrono>

struct DoF : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Depth of Field"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.do_f.name", "Depth of Field"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.do_f.description", "Depth of Field, based on CinematicDOF by Frans Bouma."); }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct Settings
	{
		bool AutoFocus = true;
		float TransitionSpeed = 0.5f;
		float2 FocusCoord = float2(0.5f, 0.5f);
		bool GameplayFocus = false;
		float FocusAreaSize = 0.2f;  // radius as a fraction of the screen height
		bool IgnorePlayer = true;
		float ManualFocusPlane = 0.4f;
		float FocalLength = 50.0f;
		float FNumber = 5.6f;
		float SensorWidthMM = 36.0f;
		float FarPlaneMaxBlur = 1.0f;
		float NearPlaneMaxBlur = 0.2f;
		bool UseAdaptiveGather = true;
		int GatherQuality = 0;
		int BokehMode = 0;
		int BokehBladeCount = 6;
		float BokehBladeRoundness = 1.0f;
		float BlurQuality = 7.0f;
		float NearFarDistanceCompensation = 1.0f;
		float BokehBusyFactor = 0.5f;
		float HighlightBoost = 0.0f;
		float PostBlurSmoothing = 0.0f;
		float PetzvalStrength = 0.0f;
		int HighlightShape = 0;
		float HighlightShapeRotationAngle = 0.0f;
		// Max blur disc radius, as a fraction of the screen width.
		float MaxNearCoCRadius = 0.025f;
		float MaxFarCoCRadius = 0.025f;
		bool targetFocus = false;
		float targetFocusFocalLength = 50.0f;
		bool consoleSelection = true;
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
		float3 PlayerBase;
		float PlayerRadius;
		float3 PlayerTop;
		float FocusAreaSize;
		float2 ViewTan;
		float2 pad;
	};
	static_assert(sizeof(DoFCB) == 176, "DoFCB must match the cbuffer layout in dof.cs.hlsl");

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
	float debugDistance = 0.0f;
	float debugFocusPlane = 0.0f;
	std::optional<float> debugPlayerDistance;  ///< Set only on frames that measured the player.
	uint currentRef = 0;

private:
	bool EnsurePostSmoothingTargets(const D3D11_TEXTURE2D_DESC& colorDesc);
	std::chrono::steady_clock::time_point nextPostSmoothingAttempt{};
};
