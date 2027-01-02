#pragma once

#include "PostProcessing/PostProcessFeature.h"

#include "PostProcessing/BokehResources.h"
#include "PostProcessing/Border.h"
#include "PostProcessing/CODBloom.h"
#include "PostProcessing/Camera.h"
#include "PostProcessing/CinematicCamera.h"
#include "PostProcessing/ColorGrading.h"
#include "PostProcessing/Composite.h"
#include "PostProcessing/DoF.h"
#include "PostProcessing/HistogramAutoExposure.h"
#include "PostProcessing/LensFlare.h"
#include "PostProcessing/LocalExposure.h"
#include "PostProcessing/MotionBlur.h"
#include "PostProcessing/PhysicalGlare.h"
#include "PostProcessing/PhysicalLens.h"
#include "PostProcessing/Vignette.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/ImageSpaceValues.h"
#include "Snapshot/Publication.h"

#include <map>

struct PostProcessing : Feature
{
	static PostProcessing* GetSingleton()
	{
		static PostProcessing singleton;
		return &singleton;
	}

	virtual inline std::string GetName() override { return "Post Processing"; }
	virtual inline std::string GetDisplayName() override { return T("feature.post_processing.name", "Post Processing"); }
	virtual inline std::string GetShortName() override { return "PostProcessing"; }
	virtual inline std::string_view GetShaderDefineName() override { return "POSTPROCESS"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::ImageSpace;
	};
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.post_processing.description", "Post Processing provides advanced image effects and enhancements to improve the visual quality of the game."),
			{ T("feature.post_processing.key_feature_1", "Customizable post-processing effects"),
				T("feature.post_processing.key_feature_2", "Supports various presets for different visual styles"),
				T("feature.post_processing.key_feature_3", "Improves overall image quality and immersion"),
				T("feature.post_processing.key_feature_4", "Includes features like bloom, depth of field, and color grading") }
		};
	}

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief The effect whose settings page is open when it has debug views, or null (the debug tabs then show Post Processing only). */
	PostProcessFeature* GetOpenEffectWithDebug() const;

	/** @brief Draws the game's current image space values as cards (the Post Processing debug tab). */
	void DrawImageSpaceDebug();
	virtual void LoadSettings(json& o_json) override;
	virtual void LoadChangedSettings(json& a_document, std::span<const std::string_view> a_changed) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void CollectPresetFiles(const json& a_settings, std::map<std::string, std::filesystem::path>& a_files) const override;
	virtual void RestoreDefaultSettings() override;
	virtual void ApplyContextualDefaults(json& a_defaults) const override;

	/** @brief Whether Post Processing wants to replace the vanilla tonemap, with the main or loading menu open or not. */
	bool WantsTonemapOwnership(bool a_mainOrLoadingOpen) const;

	/**
	 * @brief Whether the sub-feature pipeline runs this frame: Post Processing mode and owner of the tonemap.
	 *
	 * Otherwise the chain draws no sub-features, so every other entry point must bail out too.
	 */
	bool IsPipelineRunning() const;

	/**
	 * @brief Whether Color Grading wants Pumbo AutoHDR this frame (SDR tonemapper + HDR Display).
	 */
	bool WantsAutoHDR() const;

	/// Settings loaded before the pipeline exists.
	json pendingSettings = {};

	void ProcessSettings(json& o_json);
	/** @brief Loads one effect from its section of the settings, if they hold one. */
	static void LoadEffectSettings(PostProcessFeature& a_effect, const json& a_settings);
	void LoadCameraSettings(const json& a_settings);

	/// Sets each sub-feature's on/off state to the shipped default. Their values default to their
	/// Settings initializers, so this and RestoreDefaultSettings need no defaults file.
	void ApplyDefaultEnabledStates();

	/** @brief Creates every sub-feature at its shipped defaults, without GPU resources. */
	void BuildPipeline();

	enum class FeaturePipelineIndex : size_t
	{
		DoF,
		Vignette,
		LocalExposure,
		AutoExposure,
		MotionBlur,
		PhysicalGlare,
		CODBloom,
		LensFlare,
		PhysicalLens,
		Composite,
		ColorGrading,
		Camera,
		Border,
		COUNT
	};

	void UpdateVanillaEffects(bool active);
	/** @brief Whether this effect stands in for the game's own. a_active: Post Processing owns the tonemap. */
	bool Replaces(FeaturePipelineIndex a_index, bool a_active) const;

	void UpdatePipeline();

	/** @brief What the tonemap chain draws this frame, in draw order. Empty while bypassed. Call after UpdatePipeline. */
	std::vector<FeaturePipelineIndex> ChainOrder() const;

	std::array<std::unique_ptr<PostProcessFeature>, static_cast<size_t>(FeaturePipelineIndex::COUNT)> pipeline;

	BokehResources bokehResources;

	CinematicCamera::Controller cinematicCamera;

	/** @brief What the post chain reads of the game, captured once per game update. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::PostProcessing;

		Snapshot::ImageSpaceValues imageSpace{};  // the ImageSpace manager's data, with the override or current base data as its base

		bool cameraValid = false;                                                                           // the Cinematic Camera published a state
		CinematicCamera::PhysicalCameraState camera{};                                                      // valid while cameraValid
		CinematicCamera::Controller::FovState cameraFov = CinematicCamera::Controller::FovState::Inactive;  // for the menu

		// Focus points. The render side measures them from the drawn camera (FocusResolver::See).
		// The targets go by the DoF console-selection preference: console pick, TDM lock, dialogue speaker.
		std::optional<RE::NiPoint3> cameraTarget;  // the Cinematic Camera's Target mode (holds a lost target)
		std::optional<RE::NiPoint3> dofTarget;     // DoF's own target focus, while it is on
		std::optional<RE::NiPoint3> player;        // while RaceMenu is open: it wins over every other focus
		bool consoleRefSet = false;                // console selection was allowed: consoleRef is current
		uint consoleRef = 0;                       // the console pick's form id, for the DoF settings readout

		bool operator==(const Block&) const = default;
	};

	/** @brief Game thread. Runs the Cinematic Camera's update here too: its FOV write is game state. */
	static void Capture(Snapshot::Builder& a_builder);

	/** @brief Null while the adopted snapshot has none. */
	[[nodiscard]] static const CinematicCamera::PhysicalCameraState* GetActivePhysicalCameraState()
	{
		const Block* block = Snapshot::CurrentBlock<Block>();
		return block && block->cameraValid ? &block->camera : nullptr;
	}

	/** @brief The game's image space values, before Post Processing changes them. */
	[[nodiscard]] static Snapshot::ImageSpaceValues GetImageSpace()
	{
		const Block* block = Snapshot::CurrentBlock<Block>();
		return block ? block->imageSpace : Snapshot::ImageSpaceValues{};
	}

	[[nodiscard]] static CinematicCamera::Controller::FovState GetCameraFovState()
	{
		const Block* block = Snapshot::CurrentBlock<Block>();
		return block ? block->cameraFov : CinematicCamera::Controller::FovState::Inactive;
	}

	[[nodiscard]] CinematicCamera::Controller& GetCinematicCamera() { return cinematicCamera; }

	/** @brief Render thread, including the menu. Another thread reads a setting by name (CS::AdoptedSetting). */
	template <typename T>
	T* GetPipelineFeature(FeaturePipelineIndex idx)
	{
		return static_cast<T*>(pipeline[static_cast<size_t>(idx)].get());
	}

	virtual void ClearShaderCache() override;

	virtual void SetupResources() override;

	virtual void PostPostLoad() override;
	/** @brief For a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	virtual void Prepass() override;
	virtual void Reset() override;

	/** @brief Whether a Post Processing effect replaces the vanilla one this frame. Render thread. */
	bool SkipsVanillaBloom() const;
	bool SkipsVanillaDoF() const;

	enum class Gamut : uint
	{
		Rec709,
		ACEScg,
		Rec2020
	};
	struct alignas(16) CopyCB
	{
		Gamut inputGamut = Gamut::Rec709;
		Gamut outputGamut = Gamut::Rec709;
		float gamma = 1.f;
		float scale = 1.f;
	};

	/**
	 * @brief The conversion applied when the chain's output is written into the main target.
	 * @param a_colorGraded Whether Color Grading drew this frame: its output is in the display's gamut.
	 * @param a_exposureResolved Whether Composite removed the scene pre-exposure. When false the copy divides it out.
	 */
	CopyCB OutputConversion(bool a_colorGraded, bool a_exposureResolved = true) const;

	/////////////////////////////////////////////////////////////////////////////////

	std::atomic<bool> bypass = false;  // the menu writes it, and the game thread's capture reads it
};
