#pragma once

// BSWaterShader's SetupTechnique, SetupMaterial and SetupGeometry (SE 100601-100605, AE 107362-107365) as pure functions, with the changes
// CS's features make. The outputs are split by scope into material, object, frame and object-by-frame rows, which DCLF's water rows and
// the batches' computed draws (WaterNative.cpp) both use. Only the game thread's captures read the engine.

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPasses.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/UnifiedWater/WorldFlowMap.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace DCLF::Features::Water::Port
{
	// The comments give what each holds.
	namespace Address
	{
		inline constexpr Engine::Offset kViewProjJittered{ { 391664 }, { 513713 } };  // bool: WorldViewProj uses the jittered view-projection
		inline constexpr Engine::Offset kSunDir{ { 415113 }, { 528168 } };            // float[4]
		inline constexpr Engine::Offset kSunColor{ { 415117 }, { 528172 } };          // float[4]
		inline constexpr Engine::Offset kWaterLighting{ { 414848 }, { 527901 } };     // float[4]: multiplies the water colours
		inline constexpr Engine::Offset kDefaultFogColor{ { 410515 }, { 523935 } };   // float[3]: the fog colours without a fog property
		inline constexpr Engine::Offset kSsrIntensity{ { 391666 }, { 513715 } };      // float: SSRParams.x while SSR is on
		inline constexpr Engine::Offset kSsrBlur{ { 391669 }, { 513717 } };           // float: SSRParams.y
		inline constexpr Engine::Offset kSsrPerturbation{ { 391672 }, { 513719 } };   // float: SSRParams2.x
		inline constexpr Engine::Offset kWhiteTexture{ { 411503 }, { 525021 } };      // NiSourceTexture*: a normal map slot without a texture
		inline constexpr Engine::Offset kDisplacementMesh{ { 402400 }, { 516235 } };  // float[2]: the wading surface's place in the world
		inline constexpr Engine::Offset kCameraUnderwater{ { 415111 }, { 528166 } };  // bool: TESWaterSystem::SetUnderwaterVariables writes it
		inline constexpr Engine::Offset kWaterEnabled{ { 391120 }, { 513342 } };      // bool: TESWaterSystem::Enable writes it
		inline constexpr Engine::Offset kLocalMapPasses{ { 414746 }, { 527793 } };    // bool: GetRenderPasses takes the local map's path
		inline constexpr Engine::Offset kWaterLOD{ { 402322 }, { 516171 } };          // NiNode*: BGSTerrainManager's "WaterLOD" node
		inline constexpr Engine::Offset kReflectionTimer{ { 390953 }, { 513213 } };   // float: SetupMaterial's ReflectionColor.w
	}

	/** @brief One float4 row as the engine writes it. A component it leaves out is zero. */
	using Row = std::array<float, 4>;

	/** @brief SetupTechnique's switch: the raw descriptor of a pass id. */
	std::uint32_t RawDescriptor(std::uint32_t a_passEnum);

	/** @brief The per-frame state the setup functions read (CaptureFrame). */
	struct FrameInputs
	{
		std::uint32_t frame = 0;
		// RendererShadowState
		std::array<float, 3> posAdjust{};
		std::array<float, 3> previousPosAdjust{};
		std::array<float, 16> viewProj{};  // the jittered view-projection or the unjittered one, as viewProjJittered picks
		bool viewProjJittered = false;     // Address::kViewProjJittered
		float proj00 = 0.0f, proj11 = 0.0f;
		// BSShaderManager::State
		float invFrameBufferRange = 0.0f;  // +0x9C: PosAdjust.w, and 1 / it is WaterParams.w
		float timer = 0.0f;                // Address::kReflectionTimer: ReflectionColor.w
		bool interior = false;             // +0x44: the Interior descriptor bit
		// The camera's planes (NiCamera +0x160 / +0x164)
		float cameraNear = 0.0f, cameraFar = 0.0f;
		std::array<float, 4> sunDir{}, sunColor{};
		std::uint32_t renderWidth = 0, renderHeight = 0;
		// Screen-space reflections: ImageSpaceManager +0x1C0's effect, its +0x10 enabled byte, and the INI values
		bool ssrEnabled = false;
		float ssrIntensity = 0.0f, ssrBlur = 0.0f, ssrPerturbation = 0.0f;
		std::array<float, 4> waterLighting{};
		// The scene graph's fog: ShadowSceneNode[State.sceneGraph]->fogProperty
		bool hasFog = false;
		std::array<float, 3> fogNearColor{}, fogFarColor{};  // the default colour without a fog property
		float fogNear = 0.0f, fogFar = 0.0f, fogPower = 0.0f, fogClamp = 0.0f;
		std::array<float, 2> displacementCell{};  // the wading surface's place in the world, in cells
		// BGSTerrainManager's "WaterLOD" node, above vanilla LOD water and Unified Water's tiles.
		const RE::NiAVObject* waterLodRoot = nullptr;
		// For ReflectPlane.w.
		std::array<float, 3> eyePosition{};
		bool cameraUnderwater = false;
		bool waterEnabled = false;
		bool localMapPasses = false;
		bool rawWater = false;
		bool linearLighting = false;  // Linear Lighting converts the colours
		// The world's flow map. No cells in an interior, or before the map is made.
		WaterFlowMap::Grid flow;
		bool unifiedWater = false;  // Unified Water draws the distant water of this worldspace
		bool inInterior = false;    // TES's interior cell or the player's cell
		bool mapMenuOpen = false;   // kREFLECTIONS stays bound in the map menu
		bool operator==(const FrameInputs&) const = default;
	};

	/** @brief The game's part of FrameInputs, taken once per update after the water update. */
	struct GameBlock
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::WaterPort;
		FrameInputs inputs;
		// Held while a render reads its view.
		Snapshot::EngineRef white;
		ID3D11ShaderResourceView* whiteView = nullptr;
		bool operator==(const GameBlock&) const = default;
	};

	void CaptureGame(Snapshot::Builder& a_builder);

	/** @brief Render thread. Without a snapshot the water system is off in it, so no water is drawn. */
	FrameInputs CaptureFrame();

	struct TechniqueRows
	{
		Row qPosAdjust{};                                                   // VS b0 c0
		Row vposOffset{}, posAdjust{}, cameraData{}, sunDir{}, sunColor{};  // PS b0 c0-c4. VPOSOffset only with the Depth bit
	};
	TechniqueRows EvaluateTechnique(std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/** @brief What SetupMaterial reads of BSWaterShaderMaterial. */
	inline constexpr std::size_t kMaterialBytes = 0x180;
	inline constexpr std::uint16_t kMaterialNormalScroll = 0x100;  // NormalsScroll0, then NormalsScroll1
	using MaterialBytes = std::span<const std::byte, kMaterialBytes>;
	MaterialBytes BytesOf(const RE::BSWaterShaderMaterial& a_material);

	/** @brief The frame's part of SetupMaterial's rows. */
	struct MaterialFrameRows
	{
		Row fog{};       // FogParam.xy, the fog's power and its clamp
		Row lighting{};  // multiplies the three water colours. Linear Lighting converts both to its working space
		Row ssr{};       // SSRParams.xy and SSRParams2.x
	};
	MaterialFrameRows EvaluateMaterialFrame(const FrameInputs& a_frame);

	/** @brief SetupMaterial's rows with Linear Lighting's colour rewrite. Fog, water lighting, the timer and SSR come from the frame. */
	struct MaterialRow
	{
		std::array<Row, 6> vs{};   // VSFogParam, VSFogNearColor, VSFogFarColor, NormalsScroll0, NormalsScroll1, NormalsScale
		std::array<Row, 14> ps{};  // Water.hlsl's PS b1 rows c0-c13
	};
	MaterialRow EvaluateMaterial(MaterialBytes a_material, const FrameInputs& a_frame);

	/** @brief What SetupGeometry reads of a shape. Fixed until an engine write. */
	struct ObjectInputs
	{
		std::uint32_t waterFlags = 0;  // BSWaterShaderProperty +0x88
		std::uint32_t stencilBit = 0;  // +0x8C: the water type's stencil bit (2..0x80)
		std::array<float, 4> plane{};  // +0xA0: normal and constant
		RE::NiTransform world;
		float localScale = 1.0f;
		std::uint32_t vertexDescLow = 0;  // the geometry's VertexDesc low word (+0x148)
	};
	ObjectInputs CaptureObject(const RE::BSWaterShaderProperty& a_property, const RE::BSGeometry& a_geometry);

	/** @brief ObjectUV and CellTexCoordOffset (VS b2 c12, c13). */
	struct ObjectRow
	{
		Row objectUV{};            // with a flow map its size in cells and the shape's scale, else x 1 with vertex colours. w 1 with Unified Water
		Row cellTexCoordOffset{};  // written only with the Flowmap bit: the cell's place in the flow map, then in the world
	};
	ObjectRow EvaluateObject(const ObjectInputs& a_object, std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/** @brief SetupGeometry's object-by-frame rows. */
	struct GeometryRows
	{
		std::array<Row, 4> world{}, previousWorld{}, worldViewProj{};
		std::array<Row, 4> textureProj{};  // includes the object's world
		Row reflectPlane{};                // xyz the property's plane, w its distance to the eye
		Row projData{};                    // a frame value: the projection's [0][0] and [1][1]
	};
	GeometryRows EvaluateGeometry(const ObjectInputs& a_object, const FrameInputs& a_frame);

	/** @brief The six groups (Water.h, kGroupRows), each row at Water.hlsl's packoffset. */
	struct Constants
	{
		std::array<Row, kGroupRows[0]> vsTechnique{};
		std::array<Row, kGroupRows[1]> vsMaterial{};
		std::array<Row, kGroupRows[2]> vsGeometry{};
		std::array<Row, kGroupRows[3]> psTechnique{};
		std::array<Row, kGroupRows[4]> psMaterial{};
		std::array<Row, kGroupRows[5]> psGeometry{};
	};
	Constants Assemble(const TechniqueRows& a_technique, const MaterialRow& a_material, const ObjectRow& a_object, const GeometryRows& a_geometry);

	RenderPasses DeriveRenderPasses(const ObjectInputs& a_object, std::uint32_t a_renderMode, const FrameInputs& a_frame);
}
