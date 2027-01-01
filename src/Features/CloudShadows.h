#pragma once

#include "CloudCaptureWindow.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Game.h"

struct CloudShadows : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139185";

public:
	static constexpr int kMaxCloudLayers = 32;

	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::CloudShadows;

		bool climate = false;
		std::uint32_t layerCount = 0;                               // those that draw
		std::array<Snapshot::EngineRef, kMaxCloudLayers> layers{};  // keys, never dereferenced
		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	struct alignas(16) Settings
	{
		float Opacity = 0.5f;
		float pad[3];
	};

	/** @brief CloudShadowsSettings in SharedData.hlsli. */
	struct alignas(16) GpuSettings
	{
		float opacity = 0.0f;
		float occlusionCurrent = 0.0f;  // OcclusionCurrent
		float pad[2]{};
	};
	static_assert(sizeof(GpuSettings) == 16);

	Settings settings;

	virtual inline std::string GetName() override { return "Cloud Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.cloud_shadows.name", "Cloud Shadows"); }
	virtual inline std::string GetShortName() override { return "CloudShadows"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual inline std::string_view GetShaderDefineName() override { return "CLOUD_SHADOWS"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.cloud_shadows.description", "Adds realistic cloud shadows that move across the landscape, creating dynamic lighting changes as clouds pass overhead, enhancing atmospheric immersion."),
			{ T("feature.cloud_shadows.key_feature_1", "Dynamic cloud shadow projection on terrain and objects"),
				T("feature.cloud_shadows.key_feature_2", "Configurable shadow opacity for artistic control"),
				T("feature.cloud_shadows.key_feature_3", "Real-time shadow movement synchronized with cloud motion"),
				T("feature.cloud_shadows.key_feature_4", "Cubemap-based shadow calculation for accurate projection"),
				T("feature.cloud_shadows.key_feature_5", "Enhanced sky rendering integration") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	/** @brief A reflection face's sky is submitted. a_layers has a bit for each cloud layer it drew, none for a face without clouds. Render thread. */
	void NoteFaceClouds(std::uint32_t a_face, std::uint32_t a_layers);

	/** @brief The highest layer up to a_layer that every face holds, or -1 while a layer waits for its first full cube. Render thread. */
	int SelfShadowLayer(int a_layer) const;

	bool occlusionClearedWithoutClouds = false;

	/** @brief Faces the reflections camera captures per frame and frames per full cube. */
	static constexpr uint32_t kCaptureFacesPerFrame = 2;
	static constexpr uint32_t kCaptureFramesPerCube = 6 / kCaptureFacesPerFrame;

	CloudCaptureWindow captureWindow{ .framesPerCube = kCaptureFramesPerCube };

	/** @brief Counts render frames that adopted a new snapshot. A repeated render draws no faces, so it is not a gap. Render thread. */
	uint32_t CaptureFrame();
	/** @brief Whether the occlusion holds a full cube of the current sky. Every reader must ask this or OcclusionCurrent in SharedData. */
	bool OcclusionCurrent() { return captureWindow.IsCopyCurrent(CaptureFrame()); }
	bool occlusionChanged = true;

private:
	Util::FrameChecker frameChecker;
	std::array<uint32_t, 6> faceLayers{};  // a bit for each layer the face's last clouds drew
	uint32_t captureFrame = 0;
	uint64_t captureFrameRender = UINT64_MAX;

public:
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for cloud shadow opacity. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	GpuSettings GetCommonBufferData();

	int FindCloudLayer(const void* a_geometry);
	/**
	 * @brief The cloud layer a sky draw belongs to, or -1. A reflection face's draw of it also draws into the layer's occlusion, and
	 * the main view's reads that occlusion at t26. Notes that the weather has clouds.
	 * @param a_skyObjectType The sky object's type. Anything but clouds is ignored.
	 * @param a_geometry Its geometry, used only as a key.
	 */
	int CloudLayerOfDraw(std::uint32_t a_skyObjectType, const void* a_geometry);

	virtual void ReflectionsPrepass() override;

	virtual void PostPostLoad() override;
};
