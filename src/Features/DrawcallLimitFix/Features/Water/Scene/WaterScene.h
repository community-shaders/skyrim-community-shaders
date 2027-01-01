#pragma once

// Water as DCLF scene objects: tracked under the water roots, classified by the water port and listed by a census. Plain water is
// claimed, and the rest is the water batches' (WaterBatches.cpp). This folder registers it all with Core.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstdint>

namespace SceneRenderer
{
	enum class Ineligible : std::uint8_t;
	namespace SceneCapture
	{
		struct PropertyRecord;
		struct LeafView;
	}
}

namespace DCLF::Features::Water::WaterScene
{
	/** @brief The water port's material kind. */
	inline constexpr std::uint8_t kMaterialKindWater = 2;

	/** @brief t59: a WaterFrameRow, one float4 an element. */
	inline constexpr std::uint32_t kFrameRowRegister = 59;
	/**
	 * @brief The object record word with a water object's row. The next word has the row's tag. Both are DCLFTreeParams.xy, which only a tree's
	 * shading block fills.
	 */
	inline constexpr std::uint32_t kWaterRecordWord = 4;

	/** @brief Every plain surface's stencil reference. */
	inline constexpr std::uint8_t kSurfaceStencilRef = 1;

	// PropertyRecord::feature holds the water flags, and PropertyRecord::projected the plane and the cell and flow offsets.
	inline constexpr std::uint32_t kFeatureFlagsMask = 0x00FFFFFFu;  // BSWaterShaderProperty +0x88, kUnderwater (bit 5) cleared
	// SetupMaterial takes the global cube when there is no static cube, or when the material's +0x17D byte picks it.
	inline constexpr std::uint32_t kFeatureGlobalCube = 1u << 27;
	inline constexpr std::uint32_t kRowGlobalCube = 1u << 31;
	inline constexpr std::uint32_t kWaterFlagWading = 0x1;
	inline constexpr std::uint32_t kWaterFlagLod = 0x2;  // vanilla LOD water, technique 9
	/** @brief kUnderwater: GetRenderPasses copies the camera's state into it, so the record never keeps it. */
	inline constexpr std::uint32_t kWaterFlagUnderwater = 0x20;
	inline constexpr std::size_t kValuePlane = 0;  // 4 floats: the property's plane (+0xA0), normal and constant

	// BSWaterShaderMaterial's textures, and the slots SetupMaterial (SE 100604) binds them to.
	inline constexpr std::uint16_t kMaterialStaticReflection = 0x38;  // t3, unless the material's +0x17D byte picks the global cube
	inline constexpr std::uint16_t kMaterialNormal1 = 0x40;           // t4
	inline constexpr std::uint16_t kMaterialNormal2 = 0x48;           // t5
	inline constexpr std::uint16_t kMaterialNormal3 = 0x50;           // t6
	inline constexpr std::uint16_t kMaterialFlowNormals = 0x58;       // t9, with the Flowmap bit
	inline constexpr std::uint16_t kMaterialTextureFields[] = { kMaterialStaticReflection, kMaterialNormal1, kMaterialNormal2, kMaterialNormal3, kMaterialFlowNormals };

	/** @brief What SetupGeometry reads of the property. The shader computes the flow map's values from the placement. */
	struct WaterObjectRow
	{
		std::array<float, 4> plane{};
		std::uint32_t waterFlags = 0;  // +0x88 without kUnderwater
		std::uint32_t padding[3]{};
	};
	static_assert(sizeof(WaterObjectRow) == 32);

	/** @brief Water.hlsl's kDCLFWaterFrame* places. */
	enum class FrameRowEntry : std::uint32_t
	{
		Frame,         // x the framebuffer range, y the reflection timer at the render's game time, z 1 in an interior, w 1 with Unified Water
		VposOffset,    // PS b0 c0, as with the Depth bit
		CameraData,    // PS b0 c2
		SunDir,        // PS b0 c3
		SunColor,      // PS b0 c4
		Lighting,      // Port::MaterialFrameRows, as Fog and Ssr
		Fog,           // FogParam.xy, power, clamp
		FogNearColor,  // rgb
		FogFarColor,   // rgb
		Ssr,           // SSRParams.xy, SSRParams2.x
		Flow,          // WaterFlowMap::Grid
		Count
	};
	inline constexpr std::uint32_t kFrameRows = static_cast<std::uint32_t>(FrameRowEntry::Count);

	struct WaterFrameRow
	{
		std::array<std::array<float, 4>, kFrameRows> rows{};
	};
	static_assert(sizeof(WaterFrameRow) == kFrameRows * 16);

	/** @brief Install time, main thread. Registers everything in this folder. */
	void Install(Api::InstallContext& a_context);

	/** @brief Must follow the object class's registration. */
	void RegisterPort(Api::InstallContext& a_context);
	void RegisterCensus(Api::InstallContext& a_context);
	void RegisterRows(Api::InstallContext& a_context);

	/** @brief Written on the game thread, read by the census on the scene lane. */
	struct Roots
	{
		const void* waterLod = nullptr;     // TES::objLODWaterRoot, "WaterLOD"
		const void* waterSystem = nullptr;  // TESWaterSystem::waterRoot
	};
	Roots ListedRoots();

	/** @brief Why DCLF does not claim a water shape. */
	enum class Refusal : std::uint8_t
	{
		None,             // plain water, which DCLF claims
		Wading,           // the scene path does not draw it
		NoLightLimitFix,  // light passes without Light Limit Fix
		Skinned,
		Count
	};
	/** @brief Pure. Needs a water property's record. */
	Refusal RefusalOf(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf);
	/** @brief The water shapes Core tracks, as of the last walk. Fills a_out only when they changed since a_version, which it updates. */
	void TrackedShapes(std::vector<const void*>& a_out, std::uint64_t& a_version);
	/** @brief Any thread. A water shape for the census to file at the walk's end. */
	void NoteWater(const void* a_geometry);
}
