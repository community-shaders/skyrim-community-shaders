#pragma once

#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/PrecipitationOcclusion.h"

/** @brief Simulates realistic ambient lighting by calculating sky occlusion via a 3D probe array. */
struct Skylighting : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139352";

public:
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

	virtual void SetupResources() override;

	/** @brief Queues the probe update of the Prepass anchor on a frame whose sky map the probes take. */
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
		uint ArrayOrigin[3];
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

	/** @brief The probe update is submitted, so the next one counts the grid's movement (ValidMargin) from here. Render owner. */
	void NoteProbesUpdated()
	{
		updatedGridCell = gridCell;
		probesStale = false;
	}

	/** @brief This frame's zenith capture is in the zenith map. Render owner. */
	void NoteZenithCopied() { zenith = zenithDrawn; }

	// The sun's shadow mask was drawn at least once, so its cascades hold a map.
	bool sunMaskDrawn = false;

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
	// Set by the game thread at the end of a load, taken by the render side.
	std::atomic<bool> queuedResetSkylighting = true;
	// The probes hold nothing, or another place from before an interior or a reset. The next update takes none of them as history and
	// writes the reset state where it has no sample. Nothing else reads them before it (GetCommonBufferData).
	bool probesStale = true;
	// World height of the probe grid's bottom layer, from the snapped grid origin.
	float probeGridBottomZ = -FLT_MAX;
	// The probe grid's centre cell in this frame's constants, and in those of the last probe update. Render owner.
	float3 gridCell{ 0, 0, 0 }, updatedGridCell{ 0, 0, 0 };
	REX::W32::XMFLOAT4X4 OcclusionTransform;
	float4 OcclusionSHBasis4Pi;
	uint frameCount = 0;
	// Top-down occluder depth for telling which probes share a receiver's side of a roof.
	struct ZenithView
	{
		REX::W32::XMFLOAT4X4 transform;
		float3 eye;  // which the transform is relative to
		bool valid = false;
	};
	ZenithView zenith;       // what the zenith map holds
	ZenithView zenithDrawn;  // the frame's zenith capture, which the graph copies there
	// This frame's capture is the zenith one: due (BeginOcclusionFrame), and taken (PlaceSkyOcclusionMap).
	bool zenithDue = false;
	bool zenithFrame = false;
	// DCLF drew the sky map this frame (occlusionFrame). A map it did not draw holds an earlier frame's.
	bool skyMapDrawn = false;

	// The render frame BeginOcclusionFrame last ran for, and the sky direction it chose.
	std::uint64_t occlusionFrame = UINT64_MAX;
	float3 occlusionDirection;
	// The sky map's camera, which DCLF's view of the map reads.
	Snapshot::PrecipitationOcclusion::MapCamera occlusionCamera;

	/**
	 * @brief Once a frame, before the first map's camera is set up: a queued reset, the frame's quarter (frameCount, QuarterFrustum) and the
	 * sky direction (r2 sequence over the zenith disc).
	 */
	void BeginOcclusionFrame();
	/** @brief Whether the probe update takes this frame's sky map, once the occlusion point has passed. */
	bool UpdatesThisFrame() const;
	/** @brief Whether this frame's Prepass updates the probes. As UpdatesThisFrame, and all that the update needs is there. */
	bool UpdatesProbes() const;
	/**
	 * @brief The sky map's camera and projection from the frame's precipitation block, and DCLF's view of the map.
	 */
	void PlaceSkyOcclusionMap();
	/** @brief Narrows the sky map's frustum to the frame's quarter of it (frameCount). */
	static void QuarterFrustum(RE::NiFrustum& a_frustum);

	/** @brief Takes a queued reset: the next update rebuilds all probes. */
	void ResetSkylighting();

	//////////////////////////////////////////////////////////////////////////////////

	// Hooks
	/**
	 * @brief At the engine's occlusion point (Main::Draw's Precipitation::RenderOcclusion call), in place of the engine's own mask.
	 * Drawcall Limit Fix drew the precipitation mask and the sky map in the frame's shadow epoch.
	 */
	void RenderOcclusion();
	/**
	 * @brief Before the shadow maps (Deferred's Main_RenderShadowMaps hook): sets up the maps Drawcall Limit Fix draws in this frame's shadow
	 * epoch.
	 */
	void RenderOcclusionAtShadowMaps();
	/** @brief The probe grid's bottom for an eye at height a_eyeZ: the grid's snapped origin less half its height. */
	float ProbeGridBottomZ(float a_eyeZ) const;

	struct Main_Precipitation_RenderOcclusion
	{
		static void thunk();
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
			auto ui = CS_ENGINE_READ(UI, globals::game::ui);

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
