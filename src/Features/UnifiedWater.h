#pragma once
#include "OverlayFeature.h"
#include "Snapshot/FrameSnapshot.h"
#include "UnifiedWater/WaterCache.h"

#include <atomic>

/** @brief Replaces distant water tiles with LOD0 water to eliminate water LOD mismatch. */
struct UnifiedWater : OverlayFeature
{
	virtual inline std::string GetName() override { return "Unified Water"; }
	virtual std::string GetDisplayName() override { return T("feature.unified_water.name", "Unified Water"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "UnifiedWater"; }
	virtual inline std::string_view GetShaderDefineName() override { return "UNIFIED_WATER"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }
	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.unified_water.description", "Unified Water provides a comprehensive fix to water LOD mismatch by replacing distant water tiles with LOD0 (Close Water)."),
			{ T("feature.unified_water.key_feature_1", "Unifies distant and close water appearance, streamlining all lighting visuals."),
				T("feature.unified_water.key_feature_2", "Completely and fundamentally resolves water LOD mismatch issues."),
				T("feature.unified_water.key_feature_3", "Provides background systems for water geometry rendering, allowing more advanced water effects."),
				T("feature.unified_water.key_feature_4", "Improves vanilla performance by using efficient water meshes for distant water.") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	/** @brief Game thread. Whether its tiles draw the distant water of the current worldspace. */
	bool InUse() const;

	/** @brief Main thread. A hash of the load order and this plugin's version, which the water files on disk are kept under. */
	static uint64_t CacheIdentity();

	/** @brief Hook that overrides water shader material parameters during water initialization. */
	struct TESWaterSystem_InitializeWater_SetWaterShaderMaterialParams
	{
		static void thunk(RE::TESWaterForm* form, RE::BSWaterShaderMaterial* material);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that modifies CRC32 computation for water shader materials to account for unified water. */
	struct BSWaterShaderMaterial_ComputeCRC32
	{
		static int32_t thunk(RE::BSWaterShaderMaterial* material, uint32_t srcHash);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that intercepts terrain block attachment to inject unified water meshes. */
	struct BGSTerrainChunk_Attach
	{
		static void thunk(RE::BGSTerrainChunk* block);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that intercepts terrain block detachment to clean up unified water meshes. */
	struct BGSTerrainChunk_Detach
	{
		static void thunk(RE::BGSTerrainChunk* block);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that repairs shared reflection and normals materials left dangling by water removal before the engine reuses them. */
	struct TESWaterSystem_AddWater
	{
		static void thunk(RE::TESWaterSystem* waterSystem, RE::NiAVObject* water, RE::TESWaterForm* waterType, float waterHeight, const RE::BSTArray<RE::NiPointer<RE::BSMultiBoundAABB>>* multiBounds, bool noDisplacement, bool isProcedural);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that controls water mesh sub-visibility for terrain LOD nodes. */
	struct BGSTerrainNode_UpdateWaterMeshSubVisibility
	{
		static void thunk(const RE::BGSTerrainNode* node, RE::BSMultiBoundNode* waterParent);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that tracks whether an exterior worldspace is active. */
	struct TES_SetWorldSpace
	{
		static void thunk(RE::TES* tes, RE::TESWorldSpace* worldSpace, bool isExterior);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that handles sky cell destruction during worldspace cleanup. */
	struct TES_DestroySkyCell
	{
		static void thunk(RE::TES* tes);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	virtual bool HasDebugSection() const override { return true; }

	/** @brief Draws the Debug section (flow map and water cache regeneration). */
	virtual void DrawDebugSection() override;

	/** @brief Draws the debug overlay showing water cache build progress. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the overlay should be displayed. */
	virtual bool IsOverlayVisible() const override;

	/** @brief Handles post-data-load initialization: the water mesh and the caches. */
	virtual void DataLoaded() override;
	virtual void FormsUnloading() override;
	/** @brief Loads the water caches again, or builds them if the plugins changed, and waits for them. */
	virtual void FormsReloaded() override;

	virtual bool IsCore() const override { return true; }

	/** @brief Installs engine hooks for water mesh replacement and worldspace handling, and registers the capture. */
	virtual void PostPostLoad() override;

	/** @brief Game thread, once an update: hides the engine's water LOD root in interiors. */
	static void Capture(Snapshot::Builder& a_builder);

private:
	std::atomic_bool waterDataReady{ false };
	RE::NiPointer<RE::BSTriShape> waterMesh;
	WaterCache waterCache;

	RE::NiNode** gWaterLOD = nullptr;

	std::atomic_bool exteriorWorldspaceActive{ false };

	/** @brief Returns whether DataLoaded published validated water resources for hooks and shaders. */
	bool IsWaterDataReady() const;
	bool IsExteriorWorldspaceActive() const;
};
