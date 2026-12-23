#pragma once

// Water as DCLF scene objects. Water shapes are tracked under the water roots,
// classified by the water port and counted by a census. Plain water is claimed while the water epochs draw it; the rest stays
// the batch hooks'.
// The port's pure functions are Features/Water/Port. This folder registers them with Core:
// - WaterSceneFeature.cpp: ObjectClass::Water and its category roots.
// - WaterScenePort.cpp: the material port for BSWaterShaderProperty and BSWaterShaderMaterial.
// - WaterSceneCensus.cpp: what was tracked and classified, and the report line.
// - WaterSceneRows.cpp: the per-object water row (a table family), the water material pool and the frame row.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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
	/** @brief The water port's material kind. Effects registers kind 1 before it, and RegisterPort checks this. */
	inline constexpr std::uint8_t kMaterialKindWater = 2;

	/** @brief t58: the water material pool, a WaterMaterialRow per water material. The shading row's WaterMaterial names one. */
	inline constexpr std::uint32_t kMaterialPoolRegister = 58;
	/** @brief t59: the frame row, one WaterFrameRow. */
	inline constexpr std::uint32_t kFrameRowRegister = 59;
	/**
	 * @brief The object record word that carries a water object's row, with the row's tag in the next word.
	 * Words 4 and 5 are DCLFTreeParams.xy, which only a tree's shading block fills. A water property is never a tree's.
	 */
	inline constexpr std::uint32_t kWaterRecordWord = 4;

	/** @brief Every plain surface's stencil reference. */
	inline constexpr std::uint8_t kSurfaceStencilRef = 1;

	// A water property record's capture (WaterScenePort.cpp). PropertyRecord::feature holds the water flags,
	// PropertyRecord::projected holds the plane and the cell and flow offsets.
	inline constexpr std::uint32_t kFeatureFlagsMask = 0x00FFFFFFu;  // BSWaterShaderProperty +0x88, kUnderwater (bit 5) cleared
	inline constexpr std::uint32_t kFeatureCaptured = 1u << 31;       // set by every water capture
	// The material reads the global reflection cube at t3: it has no static cube, or its +0x17D byte picks the global one (SetupMaterial).
	inline constexpr std::uint32_t kFeatureGlobalCube = 1u << 27;
	/** @brief WaterObjectRow::waterFlags: the draw reads the frame's reflection cube at t3 (Water.hlsl's kDCLFWaterFlagGlobalCube). */
	inline constexpr std::uint32_t kRowGlobalCube = 1u << 31;
	/** @brief kUnderwater: GetRenderPasses copies the camera's state into it, so the record never keeps it. */
	inline constexpr std::uint32_t kWaterFlagUnderwater = 0x20;
	inline constexpr std::size_t kValuePlane = 0;    // 4 floats: the property's plane (+0xA0), normal and constant
	inline constexpr std::size_t kValueOffsets = 4;  // 4 ints as float bits: cellX, cellY, flowX, flowY (+0x90..+0x9C)

	// BSWaterShaderMaterial's texture fields (NiSourceTexture pointers): the static cube, the three normal maps and the flow normals.
	inline constexpr std::uint16_t kMaterialStaticReflection = 0x38;
	inline constexpr std::uint16_t kMaterialNormal1 = 0x40;
	inline constexpr std::uint16_t kMaterialNormal2 = 0x48;
	inline constexpr std::uint16_t kMaterialNormal3 = 0x50;
	inline constexpr std::uint16_t kMaterialFlowNormals = 0x58;
	inline constexpr std::uint16_t kMaterialTextureFields[] = { kMaterialStaticReflection, kMaterialNormal1, kMaterialNormal2, kMaterialNormal3, kMaterialFlowNormals };

	/**
	 * @brief A water object's row in the table family: what SetupGeometry reads of the property, fixed until an engine write.
	 * Port::ObjectRow is this row with the frame's flowmap values and Unified Water's rewrite applied, which needs the frame row
	 * and the placement row's world translate (Port::EvaluateObject). So the family holds only these event-scoped inputs.
	 */
	struct WaterObjectRow
	{
		std::int32_t cellX = 0, cellY = 0, flowX = 0, flowY = 0;  // as the property holds them
		std::array<float, 4> plane{};
		std::uint32_t waterFlags = 0;          // +0x88 without kUnderwater
		std::uint32_t surfaceDescriptor = 0;   // the surface pass's raw descriptor as classified (Port::kNeutralPassFrame)
		std::uint32_t generation = 0;          // the row's listing, also its tag in the record
		std::uint32_t padding = 0;
	};
	static_assert(sizeof(WaterObjectRow) == 48);

	/**
	* @brief A water material's rows as the GPU reads them: Port::MaterialRow's values, unwritten components zero, then the normal
	* scroll's rate. The draw adds the rate times the frame row's Presentation.x to NormalsScroll0 and 1, so the scroll is taken at
	* the render's game time, between the last two captures.
	*/
	struct WaterMaterialRow
	{
		std::array<std::array<float, 4>, 6> vs{};          // VS b1 c0-c5
		std::array<std::array<float, 4>, 14> ps{};         // PS b1 c0-c13
		std::array<std::array<float, 4>, 2> scrollRate{};  // NormalsScroll0 and 1's change a game second over the last capture
	};
	static_assert(sizeof(WaterMaterialRow) == 352);

	/** @brief The frame row's float4 rows, in order. */
	enum class FrameRowEntry : std::uint32_t
	{
		QPosAdjust,          // VS b0 c0 (Port::TechniqueRows)
		VposOffset,          // PS b0 c0, as with the Depth bit
		PosAdjust,           // PS b0 c1
		CameraData,          // PS b0 c2
		SunDir,              // PS b0 c3
		SunColor,            // PS b0 c4
		ProjData,            // PS b2 c5: projection [0][0] and [1][1]
		PreviousPosAdjust,   // xyz, w the framebuffer range
		Eye,                 // the main accumulator's eye position, w the reflection timer at the render's game time
		Flowmap,             // the flowmap size and the mesh flow cell offset as the engine holds them, w Unified Water's rewrite on
		UnifiedWaterFlow,    // Unified Water's flowmap width, height and offsets
		DisplacementOffset,  // the displacement mesh's CellTexCoordOffset
		WaterLighting,       // the water lighting the colours are multiplied by
		Flags,               // 1 or 0: camera under water, interior, kRAW_WATER target, Linear Lighting
		ViewProj0,           // the view-projection SetupGeometry uses (jittered or not), four rows
		ViewProj1,
		ViewProj2,
		ViewProj3,
		Presentation,        // x the game seconds from the ticket to the render's presentation time (0 or less); yzw 0
		Count
	};
	inline constexpr std::uint32_t kFrameRows = static_cast<std::uint32_t>(FrameRowEntry::Count);

	/** @brief The frame row the GPU reads at kFrameRowRegister. */
	struct WaterFrameRow
	{
		std::array<std::array<float, 4>, kFrameRows> rows{};
	};
	static_assert(sizeof(WaterFrameRow) == kFrameRows * 16);

	/** @brief Install time, main thread. Registers the water object class and everything else in this folder. */
	void Install(Api::InstallContext& a_context);

	// Within this folder.

	/** @brief Registers the material port. Must follow the object class's registration. */
	void RegisterPort(Api::InstallContext& a_context);
	/** @brief Registers the census's component and report line. */
	void RegisterCensus(Api::InstallContext& a_context);
	/** @brief Registers the water row's table family, the material pool and the frame row. */
	void RegisterRows(Api::InstallContext& a_context);

	/** @brief The roots the category capture last listed. Written on the render thread, read by the census on the scene lane. */
	struct Roots
	{
		const void* waterLod = nullptr;     // TES::objLODWaterRoot, "WaterLOD"
		const void* waterSystem = nullptr;  // TESWaterSystem::waterRoot
	};
	Roots ListedRoots();

	/** @brief What the port's derive decided for one shape, for the census. */
	struct Classification
	{
		enum Attribute : std::uint32_t
		{
			kLodBit = 1u << 0,        // the property's LOD bit (vanilla LOD water, technique 9)
			kWading = 1u << 1,        // water flag bit 0: the Wading descriptor bit
			kHint13 = 1u << 2,        // the surface pass's accumulation hint is 13
			kVertexColors = 1u << 3,  // the stencil pass is 6E or 70
			kFlowmap = 1u << 4,
			kSkinned = 1u << 5,
		};
		enum class Refusal : std::uint8_t
		{
			None,             // plain water, which DCLF claims
			Wading,           // wading or hint 13, which the scene path does not draw
			NoLightLimitFix,  // light passes without Light Limit Fix
			Skinned,
			NotCaptured,      // the property record has no water capture
			Count
		};
		std::uint32_t attributes = 0;
		Refusal refusal = Refusal::None;
		std::uint32_t waterFlags = 0;
		std::uint32_t surfaceDescriptor = 0;
		std::uint32_t stencilPass = 0;
		std::uint8_t surfaceHint = 0;
	};
	/** @brief Pure. The port's classification of a water leaf whose property record has the water capture. */
	Classification ClassifyLeaf(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf);
	/**
	 * @brief The water shapes Core tracks, as of the last walk: native draws those its epochs do not claim from these. Fills a_out only
	 * when they changed since a_version, which it updates.
	 */
	void TrackedShapes(std::vector<const void*>& a_out, std::uint64_t& a_version);
	/** @brief Any thread the port's derive runs on. Queues a_classification of the geometry keyed a_geometry for the census. */
	void NoteClassified(const void* a_geometry, const Classification& a_classification);
	/** @brief Render thread. The material pool's sizes for the census line. */
	struct PoolSizes
	{
		std::uint32_t materialRows = 0, materialMembers = 0;
		bool cameraUnderwater = false;
	};
	PoolSizes CurrentPoolSizes();
}
