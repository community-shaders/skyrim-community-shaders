#pragma once

#include "Buffer.h"
#include "Utils/Game.h"
#include "Utils/NativeHooks.h"
#include "Utils/Setting.h"

#define SSSS_N_SAMPLES 21

/** @brief Simulates light penetration through translucent materials like skin using screen-space blur techniques. */
struct SubsurfaceScattering : Feature
{
public:
	/** @brief Binds the settings the frame revisions follow (SSMode, EnableCharacterLighting). */
	SubsurfaceScattering();

	struct DiffusionProfile
	{
		float BlurRadius;
		float Thickness;
		float3 Strength;
		float3 Falloff;
	};

	enum ScatterMode : int
	{
		kPreScatter = 0,
		kPostScatter = 1,
		kPreAndPostScatter = 2,
	};

	struct Settings
	{
		// Applied to the engine's character light (ApplyCharacterLight). No graph state depends on them.
		CS::Setting<std::uint32_t> EnableCharacterLighting = 0;
		CS::Setting<float> CharacterLightingStrength = 1.0f;
		// The render graph's programs and passes follow it through a frame revision.
		CS::Setting<int> SSMode = 1;
		int ScatterMode = kPreAndPostScatter;
		DiffusionProfile BaseProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 0.56f, 0.56f, 0.56f } };
		DiffusionProfile HumanProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 1.0f, 0.37f, 0.3f } };
		uint BurleySamples = 16;
		float4 MeanFreePathBase = { 0.56f, 0.56f, 0.56f, 2.67f };
		float4 MeanFreePathHuman = { 1.0f, 0.37f, 0.3f, 2.67f };
	};

	Settings settings;

	float CharacterLightingStrengthOriginal = -1.0f;

	struct alignas(16) Kernel
	{
		float4 Sample[SSSS_N_SAMPLES];
	};
	STATIC_ASSERT_ALIGNAS_16(Kernel);

	struct alignas(16) BlurCB
	{
		Kernel BaseKernel;
		Kernel HumanKernel;
		float4 BaseProfile;
		float4 HumanProfile;
		float SSSS_FOVY;
		uint BurleySamples;
		uint ScatterMode;
		uint pad;
		float4 MeanFreePathBase;
		float4 MeanFreePathHuman;
		uint DispatchOrigin[2]{};
		uint padOrigin[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(BlurCB);

	ConstantBuffer* blurCB = nullptr;
	BlurCB blurCBData{};

	/** @brief Kernel offset range of the separable blur, in kernel units. */
	static constexpr float kKernelRange = SSSS_N_SAMPLES > 20 ? 3.0f : 2.0f;

	/** @brief World-space bounding spheres of the faces drawn this frame. */
	struct SkinBounds
	{
		std::vector<RE::NiBound> spheres;  ///< One bound per facegen pass.
		bool fullScreen = false;

		/** @brief Returns true when no face was drawn. */
		[[nodiscard]] bool Empty() const { return !fullScreen && spheres.empty(); }
		/** @brief Forgets the frame's faces, keeping the storage. */
		void Clear()
		{
			spheres.clear();
			fullScreen = false;
		}
		/**
		 * @brief Records a geometry's world bound, or flags the frame full screen if the bound is unusable.
		 * @param a_geometry The face geometry being drawn.
		 */
		void Add(RE::BSGeometry* a_geometry);
	};

	bool validMaterial = true;
	bool updateKernels = true;
	SkinBounds skinBounds;
	/** @brief The frame drew skin: set by BSLightingShader_SetupSkin and Drawcall Limit Fix's commit, cleared once the passes run. */
	bool validMaterials = false;

	Texture2D* blurHorizontalTemp = nullptr;
	Texture2D* diffuseNoAlbedoTex = nullptr;

	ID3D11ComputeShader* prepassSS = nullptr;
	ID3D11ComputeShader* prepassBurleySS = nullptr;
	ID3D11ComputeShader* horizontalSSBlur = nullptr;
	ID3D11ComputeShader* verticalSSBlur = nullptr;
	ID3D11ComputeShader* burleySS = nullptr;
	RE::BGSKeyword* isBeastRaceKeyword = nullptr;

	virtual inline std::string GetName() override { return "Subsurface Scattering"; }
	virtual std::string GetDisplayName() override { return T("feature.subsurface_scattering.name", "Subsurface Scattering"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "SubsurfaceScattering"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SSS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.subsurface_scattering.description", "Subsurface Scattering simulates light penetration through translucent materials like skin, creating more realistic character lighting.\nThis technique makes organic materials appear more lifelike and natural."),
			{ T("feature.subsurface_scattering.key_feature_1", "Realistic skin lighting"),
				T("feature.subsurface_scattering.key_feature_2", "Light penetration simulation"),
				T("feature.subsurface_scattering.key_feature_3", "Separate profiles for different materials"),
				T("feature.subsurface_scattering.key_feature_4", "Enhanced character appearance"),
				T("feature.subsurface_scattering.key_feature_5", "Configurable scattering properties") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Creates GPU resources including constant buffers and temporary render textures. */
	virtual void SetupResources() override;
	/** @brief Resets per-frame state: the kernels, and in plain D3D11 the character light. */
	virtual void Reset() override;

	/**
	 * @brief Writes the settings into the engine's character light. Main thread: graph modes once per game update after the
	 * capture (Snapshot/SideEffects, the adopted values), plain D3D11 at each frame's end (Reset).
	 */
	void ApplyCharacterLight(bool a_enabled, float a_strength);
	virtual void RestoreDefaultSettings() override;

	/** @brief Draws the ImGui settings panel for Subsurface Scattering configuration. */
	virtual void DrawSettings() override;

	/**
	 * @brief Evaluates a Gaussian function modulated by a diffusion profile's falloff.
	 * @param a_profile The diffusion profile providing falloff parameters.
	 * @param variance The Gaussian variance.
	 * @param r The radial distance from the sample center.
	 * @return Per-channel Gaussian weights.
	 */
	float3 Gaussian(DiffusionProfile& a_profile, float variance, float r);

	/**
	 * @brief Computes a multi-Gaussian skin diffusion profile at the given distance.
	 * @param a_profile The diffusion profile providing falloff parameters.
	 * @param r The radial distance from the sample center.
	 * @return Per-channel profile weights combining multiple Gaussian terms.
	 */
	float3 Profile(DiffusionProfile& a_profile, float r);

	/**
	 * @brief Precomputes a separable SSS blur kernel from a diffusion profile.
	 * @param a_profile The diffusion profile to generate the kernel from.
	 * @param kernel Output kernel structure populated with sample offsets and weights.
	 */
	void CalculateKernel(DiffusionProfile& a_profile, Kernel& kernel);

	/**
	 * @brief The blur constants for this frame: the kernels from Reset, the camera's field of view and the settings.
	 * @param a_mode The SSMode the passes run (0 separable, 1 Burley); the scatter mode applies to the separable blur only.
	 */
	BlurCB BuildBlurConstants(int a_mode);

	/**
	 * @brief Returns how far the separable blur can read from a skin pixel, as a world-space box padding.
	 * @return Zero for Burley, whose reads are gated by the skin mask.
	 */
	float GetDispatchPadding() const;

	/**
	 * @brief Resolves the screen rectangle the D3D11 compute passes must cover.
	 * @return The padded union of the faces drawn this frame in render-area pixels, or the whole render area.
	 */
	Util::ScreenRect GetDispatchRect() const;

	/** @brief Dispatches the SSS blur compute shaders (prepass, horizontal, vertical or Burley), or nothing when they run on the render graph. */
	void DrawSSS();

	/** @brief Creates the D3D11 path's textures when they are missing: at setup, or when the render-graph path falls back. */
	void EnsureD3D11Resources();

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Releases all cached compute shaders for recompilation. */
	virtual void ClearShaderCache() override;
	/** @brief Returns the diffuse extraction prepass compute shader, compiling on first use. */
	ID3D11ComputeShader* GetComputeShaderPrepass();
	/** @brief Returns the horizontal separable SSS blur compute shader, compiling on first use. */
	ID3D11ComputeShader* GetComputeShaderHorizontalBlur();
	/** @brief Returns the vertical separable SSS blur compute shader, compiling on first use. */
	ID3D11ComputeShader* GetComputeShaderVerticalBlur();
	/** @brief Returns the Burley SSS compute shader, compiling on first use. */
	ID3D11ComputeShader* GetComputeShaderBurley();

	/** @brief Looks up the beast race keyword after game data is loaded. */
	virtual void DataLoaded() override;
	/** @brief Installs the BSLightingShader geometry setup hook after plugin load. */
	virtual void PostPostLoad() override;

	/**
	 * @brief Detects face/face-gen materials and flags beast race status for shader permutations.
	 * @param Pass The render pass being set up.
	 */
	void BSLightingShader_SetupSkin(RE::BSRenderPass* Pass);

	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
			NativeHooks::ReplacedBy<BSLightingShader_SetupGeometry>("the object records (Integrations/SubsurfaceScattering)");
			logger::info("[SSS] Installed hooks");
		}
	};
};
