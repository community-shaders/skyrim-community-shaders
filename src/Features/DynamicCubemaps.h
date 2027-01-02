#pragma once

#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

/**
 * Handles menu open and close events.
 */

/**
 * Processes a menu open/close event notification.
 * @param a_event The menu open/close event.
 * @param a_eventSource The event source.
 * @return The event notification control value.
 */

/**
 * Registers this handler to receive menu events.
 * @return `true` if registration succeeds, `false` otherwise.
 */
class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
{
public:
	virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>* a_eventSource);
	static bool Register();
};

/**
	 * Feature that generates dynamic cube maps for environment mapping and reflections.
	 *
	 * Manages GPU resources and compute passes to capture and process environmental
	 * data into cube maps for real-time reflections and specular irradiance calculations.
	 */
struct DynamicCubemaps : Feature
{
public:
	DynamicCubemaps();

	const std::string defaultDynamicCubeMapSavePath = "Data\\textures\\DynamicCubemaps";

	// Reflection capture

	struct alignas(16) UpdateCubemapCB
	{
		float3 CameraPreviousPosAdjust;
		uint CaptureIndex;
		float CaptureDeltaTime;
		uint ResetCapture;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(UpdateCubemapCB);

	struct alignas(16) CaptureLightingState
	{
		float ReferenceLuminance;
		uint PendingResetMask;
		uint Reset;
		uint Initialized;
	};
	STATIC_ASSERT_ALIGNAS_16(CaptureLightingState);

	float3 cameraPreviousPosAdjust[2] = {};
	float previousCaptureTime[2] = {};

	bool activeReflections = false;
	bool fakeReflections = false;

	// Set by the game thread's menu event (the end of a load) and by the render side, taken by the render side's next capture.
	std::atomic<bool> resetCapture[2] = { true, true };
	bool resetTaken[2] = {};  // render owner: a taken reset, until a capture with it is submitted
	bool cubemapValid[2] = {};
	float previousHoursPassed = 0.0f;

	/** @brief Where the update pipeline is: a cubemap, and which of its three frames is due. */
	struct UpdatePosition
	{
		bool reflections = false;
		uint32_t frame = 0;
	};

	UpdatePosition nextUpdate;

	// The published id of the reflections cubemap the next frame's draws read, or empty for none.
	std::string_view boundReflectionsId;

	// Editor window

	struct Settings
	{
		uint EnabledCreator = false;
		// Chooses the SSR shader's permutation (ENABLESSR).
		CS::Setting<std::uint32_t> EnabledSSR = 1;
		float4 CubemapColor{ 1.0f, 1.0f, 1.0f, 0.0f };
	};

	/** @brief In the feature buffer. */
	struct GpuSettings
	{
		uint EnabledCreator = false;
		uint EnabledSSR = true;
		uint pad0[2];
		float4 CubemapColor{ 1.0f, 1.0f, 1.0f, 0.0f };
	};
	static_assert(sizeof(GpuSettings) == 32);

	Settings settings;
	GpuSettings GetCommonBufferData() const;

	/** @brief One frame's work of the update pipeline. */
	struct UpdateStep
	{
		bool reflections = false;      // the reflections cubemap; else the environment one
		bool capture = false;          // capture and infer, then copy mip 0 and build the mips for the irradiance
		uint32_t irradianceStart = 0;  // the specular irradiance mips [irradianceStart, irradianceEnd)
		uint32_t irradianceEnd = 0;
		bool publish = false;  // encode BC6H and publish
		UpdatePosition next;
		// The capture's, which its cubemap's next capture blends from.
		float captureTime = 0.0f;
		float3 captureEye;
	};

	/** @brief Before a step: resets the capture after a game time jump. */
	void BeginUpdate();

	/** @brief The same one until StepDone. */
	UpdateStep NextUpdateStep() const;

	/** @brief Also sets a_step's captureTime and captureEye. */
	UpdateCubemapCB CaptureConstants(UpdateStep& a_step);

	/** @brief a_step's work is submitted: advances past it. */
	void StepDone(const UpdateStep& a_step);

	void PostDeferred();

	virtual inline std::string GetName() override { return "Dynamic Cubemaps"; }
	virtual std::string GetDisplayName() override { return T("feature.dynamic_cubemaps.name", "Dynamic Cubemaps"); }
	virtual inline std::string GetShortName() override { return "DynamicCubemaps"; }
	virtual inline std::string_view GetShaderDefineName() override { return "DYNAMIC_CUBEMAPS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kMaterials; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.dynamic_cubemaps.description", "Provides real-time environment mapping and reflections by generating dynamic cube maps that capture the surrounding environment, enabling realistic reflections on surfaces."),
			{ T("feature.dynamic_cubemaps.key_feature_1", "Real-time environment capture for realistic reflections"),
				T("feature.dynamic_cubemaps.key_feature_2", "Dynamic cube map generation based on camera position"),
				T("feature.dynamic_cubemaps.key_feature_3", "Enhanced water reflections with environmental details"),
				T("feature.dynamic_cubemaps.key_feature_4", "Optimized cubemap inference and irradiance calculation") } };
	};

	/**
 * Indicates whether the feature applies shader defines to the given shader type.
 * @returns Always `true`.
 */
	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/**
	 * Declares the graph passes that update the cubemaps, and makes their textures.
	 */
	virtual void SetupResources() override;
	virtual void Reset() override;

	virtual void SaveSettings(json&) override;
	virtual void LoadSettings(json&) override;
	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;
	virtual void DataLoaded() override;

	virtual void ClearShaderCache() override;

	virtual bool IsCore() const override { return true; };
};
