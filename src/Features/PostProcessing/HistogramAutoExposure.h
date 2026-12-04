#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"

struct HistogramAutoExposure : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Histogram Auto Exposure"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.histogram_auto_exposure.name", "Histogram Auto Exposure"); }
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.histogram_auto_exposure.description",
			"Auto exposure and eye adaptation method that uses a histogram to calculate average screen brightness. Expects HDR linear RGB inputs.");
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }
	virtual bool IsActive() const override;

	/// This feature no longer writes to the main texture.
	/// It only computes the adaptation value which is consumed by the Composite pass.
	virtual bool WritesToMainTexture() const override { return false; }

	struct Settings
	{
		float ExposureCompensation = 0.f;

		// auto exposure
		float2 AdaptationRange = { -2.f, 6.f };  // Scene EV100: L = 2^(EV100 - 3) cd/m^2, K = 12.5.
		float2 AdaptArea = { .6f, .6f };

		float AdaptSpeed = 1.5f;

		// purkinje
		float PurkinjeStartEV = 1.5f;  // Scene EV100 before exposure, same calibration as AdaptationRange.
		float PurkinjeMaxEV = -1.f;    // Scene EV100 before exposure.
		float PurkinjeStrength = 0.f;
	} settings;

	// buffers
	struct alignas(16) AutoExposureCB
	{
		float2 AdaptArea;
		float2 AdaptationRange;
		float AdaptLerp;
		float ExposureCompensation;
		float PurkinjeStartEV;
		float PurkinjeMaxEV;
		float PurkinjeStrength;
		float ExposureTarget;  // Metered luminance after exposure, before tone mapping.

		float pad[2];
	};
	static_assert(sizeof(AutoExposureCB) == 48);
	static_assert(offsetof(AutoExposureCB, ExposureTarget) == 36);

	/**
	 * @brief The constants Draw uploads, also latched by the ORG path (ORG/ORGHistogramAutoExposure.cpp).
	 * @param a_reset Whether the adaptation starts over this frame (it then takes the measured value at once).
	 */
	AutoExposureCB Constants(bool a_reset) const;

	/** @brief CS_Histogram's group counts for an input a_width by a_height. */
	static std::array<uint32_t, 2> HistogramGroups(uint a_width, uint a_height);

	std::unique_ptr<ConstantBuffer> autoExposureCB = nullptr;
	std::unique_ptr<StructuredBuffer> histogramSB = nullptr;
	std::unique_ptr<StructuredBuffer> adaptationSB = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> histogramCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> histogramAvgCS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief The luminance histogram and the exposure readouts. Reading it back runs only while this is drawn. */
	virtual void DrawDebugSection() override;
	void DrawCameraExposureReadout();

	virtual void Draw(TextureInfo&) override;

	/// Get the adaptation structured buffer SRV (contains a single float: adapted luminance).
	/// Used by the Composite pass to apply exposure.
	ID3D11ShaderResourceView* GetAdaptationSRV() const { return adaptationSB && !resetAdaptation ? adaptationSB->SRV() : nullptr; }

	/// Get the constant buffer containing exposure parameters (for Composite pass).
	ID3D11Buffer* GetConstantBuffer() const { return autoExposureCB ? autoExposureCB->CB() : nullptr; }

	// Histogram visualization
	winrt::com_ptr<ID3D11Buffer> histogramStagingBuffer = nullptr;
	winrt::com_ptr<ID3D11Buffer> adaptationStagingBuffer = nullptr;
	std::array<uint32_t, 256> histogramData = {};
	float adaptationValue = 0.f;
	bool resetAdaptation = true;
	bool histogramReadbackRequested = false;
	int64_t histogramReadbackRequestFrame = -1;
	int64_t exposureReadbackRequestFrame = -1;
	int64_t adaptationReadbackFrame = -1;

	/** @brief What the settings UI and the debug log want read back from this frame's buffers. */
	struct Readbacks
	{
		bool histogram = false;   // the histogram panel is open
		bool adaptation = false;  // the panel or the Auto ISO meter
	};
	Readbacks WantedReadbacks() const;

	struct ExposureParameters
	{
		float2 LuminanceRange;
		float CompensationEV = 0.0f;
		float ExposureAtISO100 = 1.0f;
		float ExposureTarget = 0.18f;
	};
	ExposureParameters GetExposureParameters() const;
	/// Last completed GPU metering result; never waits for the GPU.
	float GetPreExposure();
	std::array<winrt::com_ptr<ID3D11Buffer>, 3> preExposureReadback;
	std::array<bool, 3> preExposureReadbackPending{};
	std::array<uint, 3> preExposureReadbackFrames{};
	uint preExposureCompletedFrame = 0;
	float preExposureLuminance = 0.18f;
};
