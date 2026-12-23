#pragma once

#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Utils/Setting.h"

/** @brief Simulates realistic ambient lighting by calculating sky occlusion via a 3D probe array. */
struct Skylighting : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139352";

public:
	/** @brief Binds the reset count the probe volumes are declared on. */
	Skylighting();

	virtual inline std::string GetName() override { return "Skylighting"; }
	virtual std::string GetDisplayName() override { return T("feature.skylighting.name", "Skylighting"); }
	virtual inline std::string GetShortName() override { return "Skylighting"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "SKYLIGHTING"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.skylighting.description", "Simulates realistic ambient lighting by calculating sky occlusion and directional lighting, providing more accurate and natural illumination in outdoor environments."),
			{ T("feature.skylighting.key_feature_1", "Sky occlusion calculation for ambient lighting"),
				T("feature.skylighting.key_feature_2", "Directional skylighting based on environment geometry"),
				T("feature.skylighting.key_feature_3", "Enhanced ambient lighting for outdoor scenes"),
				T("feature.skylighting.key_feature_4", "Support for varying sky illumination intensities"),
				T("feature.skylighting.key_feature_5", "Integration with existing lighting systems") } };
	};

	virtual bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings panel for Skylighting configuration. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Creates GPU resources including occlusion textures, probe arrays, and samplers. */
	virtual void SetupResources() override;
	/** @brief Releases cached compute shaders and recompiles them. */
	virtual void ClearShaderCache() override;
	/** @brief Compiles the probe update compute shader from HLSL source. */
	void CompileComputeShaders();

	/** @brief Dispatches the probe update compute shader during the prepass stage. */
	virtual void Prepass() override;

	/** @brief Installs rendering hooks and registers event handlers after plugin load. */
	virtual void PostPostLoad() override;


	//////////////////////////////////////////////////////////////////////////////////

	struct Settings
	{
		float MaxZenith = 3.1415926f / 2.f;  // 90 deg
		float MinDiffuseVisibility = 0.1f;
		float MinSpecularVisibility = 0.1f;
	} settings;

	struct SkylightingCB
	{
		REX::W32::XMFLOAT4X4 OcclusionViewProj;
		REX::W32::XMFLOAT4X4 ZenithViewProj;
		float4 OcclusionSHBasis4Pi;  // SH basis of the occlusion direction, times 4 pi; evaluated once per capture

		float3 PosOffset;  // cell origin in camera model space
		uint _pad0;
		uint ArrayOrigin[3];  // xyz: array origin, w: max accum frames
		uint _pad1;
		int ValidMargin[4];

		float3 ZenithOffset;  // eye movement since the zenith capture
		uint ZenithValid;

		float MinDiffuseVisibility;
		float MinSpecularVisibility;
		uint AccumulateOcclusion;  // 0 on zenith frames, whose capture is not a sky visibility sample
		uint _pad2;
	};
	static_assert(sizeof(SkylightingCB) % 16 == 0);

	/**
	 * @brief Builds the skylighting constant buffer data from current probe array state.
	 * @param a_inWorld Whether the player is currently in an exterior worldspace.
	 * @return Populated SkylightingCB structure, or zeroed if not in world or map menu is open.
	 */
	SkylightingCB GetCommonBufferData(bool a_inWorld);

	/** @brief The probe update runs this frame: the next one counts the grid's movement (ValidMargin) from here. Render owner. */
	void NoteProbesUpdated()
	{
		updatedGridCell = gridCell;
		probesStale = false;
	}

	/** @brief The probe array (t50) and shadow visibility (t53) views D3D11 readers bind: the render graph's while its probe update runs. */
	ID3D11ShaderResourceView* ProbeArraySRV() const;
	ID3D11ShaderResourceView* ShadowVisibilitySRV() const;
	/** @brief The roof coverage (t51) and zenith capture (t52) views D3D11 readers bind: the render graph's while its probe update runs. */
	ID3D11ShaderResourceView* ProbeCoverageSRV() const;
	ID3D11ShaderResourceView* ZenithSRV() const;

	winrt::com_ptr<ID3D11SamplerState> comparisonSampler = nullptr;

	Texture2D* texOcclusion = nullptr;
	Texture2D* texZenithOcclusion = nullptr;
	Texture3D* texProbeArray = nullptr;
	Texture3D* texAccumFramesArray = nullptr;
	Texture3D* texProbeCoverage = nullptr;
	Texture3D* texShadowBitmask = nullptr;
	Texture3D* texShadowVisibility = nullptr;

	ID3D11ShaderResourceView* shadowCascadeSRV = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> probeUpdateCompute = nullptr;

	// misc parameters
	uint probeArrayDims[3] = { 256, 256, 128 };
	float occlusionDistance = 10000.f;
	// Slack below the probe grid for eye movement between the grid update and the occlusion render.
	static constexpr float OCCLUSION_BELOW_GRID_MARGIN = 512.f;
	// Every Nth occlusion capture looks straight down instead; coprime with the 4 frustum quadrants so none is starved.
	static constexpr uint ZENITH_INTERVAL = 7;
	static constexpr float ZENITH_OCCLUSION_EXTENT = 4096.f;
	// Matches Skylighting::COVERAGE_UNKNOWN in Skylighting.hlsli.
	static constexpr uint COVERAGE_UNKNOWN = 2;

	// cached variables
	// Set by the game thread's menu event (the end of a load), taken by the render side.
	std::atomic<bool> queuedResetSkylighting = true;
	// Raised by each reset on the render graph: the probe volumes are declared on it, so a reset is a new version of each.
	// Not a saved setting.
	CS::Setting<std::uint32_t> resets = 0;
	// D3D11 volumes only: frames in an interior cell so far, freed past kReleaseInteriorFrames.
	/** @brief The probes hold the place before the interior: the next update takes none of them as history. */
	bool probesStale = false;
	uint32_t interiorFrames = 0;
	static constexpr uint32_t kReleaseInteriorFrames = 60;
	bool probeVolumesFailed = false;
	uint probeVolumesFailFrame = 0;
	static constexpr uint kProbeVolumeRetryFrames = 300;
	bool inOcclusion = false;
	// World height of the probe grid's bottom layer, from the snapped grid origin.
	float probeGridBottomZ = -FLT_MAX;
	// The probe grid's centre cell in this frame's constants, and in those of the last probe update. Render owner.
	float3 gridCell{ 0, 0, 0 }, updatedGridCell{ 0, 0, 0 };
	REX::W32::XMFLOAT4X4 OcclusionTransform;
	float4 OcclusionSHBasis4Pi;
	uint frameCount = 0;
	// Top-down occluder depth for telling which probes share a receiver's side of a roof.
	REX::W32::XMFLOAT4X4 ZenithTransform;
	float3 zenithEyePos;
	bool zenithValid = false;
	// This frame's capture is the zenith one: due (zenithDue, BeginOcclusionFrame), and taken (RenderSkyOcclusionMap).
	bool zenithDue = false;
	bool zenithFrame = false;
	// The capture is relative to the main camera, whose eye is only current in the next in-world buffer update.
	bool zenithEyePending = false;

	// The frame the occlusion maps' frame state was begun for (BeginOcclusionFrame: the render frame, RenderGraph::FrameClock), and the sky direction it chose.
	std::uint64_t occlusionFrame = UINT64_MAX;
	float3 occlusionDirection;
	// Graph mode: the sky map's camera (PlaceSkyOcclusionMap), which DCLF's view of the map reads.
	Snapshot::PrecipitationOcclusion::MapCamera occlusionCamera;

	/**
	 * @brief Once a frame, before the first map's camera is set up (at the shadow maps when Drawcall Limit Fix draws the maps there, else
	 * at the engine's occlusion point): a queued reset (no grid bottom yet: no floor), the frame's quarter (frameCount, SetViewFrustum) and
	 * the sky direction (r2 sequence over the zenith disc).
	 */
	void BeginOcclusionFrame();
	/** @brief A frame's sample of the sky map: the direction it looks along and its box's size. */
	struct SkyMapSample
	{
		float3 direction;
		float cubeSize;
	};
	/** @brief The frame's sample, the zenith one when it is due and a_zenithReady (zenithFrame). */
	SkyMapSample BeginSkyMap(bool a_zenithReady);
	/** @brief Keeps the projection of the sample BeginSkyMap gave, for the probe update. */
	void KeepSkyProjection(const REX::W32::XMFLOAT4X4& a_projection);
	/**
	 * @brief Graph mode: the sky map's camera and projection from the frame's precipitation block, and DCLF's view of the map. No engine
	 * call and no engine state. ORGSkylighting clears the map after the probe update read it.
	 */
	void PlaceSkyOcclusionMap();
	/** @brief D3D11: the engine culls and draws the sky map, into texOcclusion or texZenithOcclusion swapped in for the precipitation target. */
	void RenderSkyOcclusionMap(RE::Precipitation* a_precip);
	/** @brief The frame's quarter of the sky map (frameCount), which SetViewFrustum applies inside the engine's ComputeProjection. */
	static void QuarterFrustum(RE::NiFrustum& a_frustum);

	/** @brief Clears the accumulation frames array to force a full rebuild of skylighting probes. */
	void ResetSkylighting();
	/** @brief The probe update on the render graph in graph mode, whose volumes replace the D3D11 ones; false: D3D11's dispatch. */
	bool UpdateProbesOnGraph();
	/** @brief Keeps a_shadowMap, the sun's shadow cascades (the shadow mask's t4). */
	void CaptureShadowCascadeSRV(ID3D11ShaderResourceView* a_shadowMap);
	/**
	 * @brief Creates the D3D11 probe volumes when missing and queues a rebuild. Outside graph mode only.
	 * @return True when the volumes exist. A failed allocation leaves all five null and is retried after kProbeVolumeRetryFrames.
	 */
	bool EnsureProbeVolumes();
	/** @brief Frees the D3D11 probe volumes; nothing samples them inside an interior cell. */
	void ReleaseProbeVolumes();
	/** @brief Binds the probe volumes and zenith map to the pixel shader slots. */
	void BindProbeVolumes();

	std::chrono::time_point<std::chrono::system_clock> lastUpdateTimer = std::chrono::system_clock::now();

	//////////////////////////////////////////////////////////////////////////////////

	/**
	 * @brief The Utility technique (without UtilityGeneralStart) the occlusion map draws a geometry with, or 0 when it
	 * draws none: the rule GetPrecipitationOcclusionMapRenderPassesImpl applies. a_skylighting selects this feature's
	 * own map (inOcclusion) rather than the precipitation mask. Reads only the property, the geometry and its fade
	 * node's BSX flags, so Drawcall Limit Fix's native variant of the map classifies its objects with it too.
	 */
	// a_ignoreRadius: the technique as if the geometry passed the size test (worldBound.radius > 32); Drawcall Limit Fix applies
	// that test on the GPU, against the object's bound when it draws.
	static std::uint32_t OcclusionTechnique(const RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, bool a_skylighting, bool a_ignoreRadius = false);

	// Hooks
	struct BSLightingShaderProperty_GetPrecipitationOcclusionMapRenderPassesImpl
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, uint32_t renderMode, RE::BSGraphics::BSShaderAccumulator* accumulator);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief At the engine's occlusion point (Main::Draw's Precipitation::RenderOcclusion call). On D3D11 the engine renders the
	 * precipitation mask and the sky map. In graph mode Drawcall Limit Fix drew both in the frame's shadow epoch.
	 */
	void RenderOcclusion();
	/**
	 * @brief Graph mode, before the shadow maps (Deferred's Main_RenderShadowMaps hook): sets up the maps Drawcall Limit Fix draws this
	 * frame (DrawcallLimitFix::OcclusionReady), so its shadow epoch at the shadow maps' end draws them. Nothing reads either map before
	 * the Prepass.
	 */
	void RenderOcclusionAtShadowMaps();
	/** @brief The probe grid's bottom (probeGridBottomZ) for an eye at height a_eyeZ: the grid's snapped origin less half its height. */
	float ProbeGridBottomZ(float a_eyeZ) const;

	struct Main_Precipitation_RenderOcclusion
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetViewFrustum
	{
		static void thunk(RE::NiCamera* a_camera, RE::NiFrustum* a_frustum);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Returns no alpha group once the engine's fixed alpha group pool is full, instead of overrunning it. */
	struct BSShaderAccumulator_StartGroupingAlphas
	{
		static constexpr std::uint32_t VANILLA_POOL_SIZE = 512;
		static constexpr std::uint32_t POOL_SIZE = VANILLA_POOL_SIZE * 2;
		static inline std::uint32_t poolCapacity = VANILLA_POOL_SIZE;

		/** @brief Repoints the engine's alpha group pool to a POOL_SIZE buffer, keeping the vanilla pool if its references are not all found. */
		static void GrowPool();

		static RE::BSBatchRenderer::GeometryGroup* thunk(RE::BSShaderAccumulator* accumulator, RE::NiBound* bound);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Event handler
	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*);

		static bool Register()
		{
			static MenuOpenCloseEventHandler singleton;
			auto ui = CS_ENGINE_READ(UI, Other, globals::game::ui);

			if (!ui) {
				logger::error("UI event source not found");
				return false;
			}

			ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

			logger::info("Registered {}", typeid(singleton).name());

			return true;
		}
	};
};
