#pragma once

// The water port: every BSWaterShader constant computed from engine objects without the engine's setup.
// BSWaterShader SetupTechnique, SetupMaterial and SetupGeometry (SE 100601-100605, AE 107362-107365) and
// BSWaterShaderProperty::GetRenderPasses (WaterPasses.h) as pure functions, with the rewrites CS's own hooks apply.
// The outputs are split by scope: a material row,
// an object row, a frame row, and the object-by-frame geometry rows. Assemble puts them in the latch's layout (Water.h DrawConstants).
// DCLF's water rows and the batch hooks' computed draws (WaterNative.cpp) both come from them.
// The captures read the engine on the render thread. Everything else is pure.

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPasses.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Snapshot/FrameSnapshot.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace DCLF::Features::Water::Port
{
	// Address Library ids of what the setup functions read. The comments give SE 1.5.97's addresses.
	namespace Address
	{
		inline constexpr Engine::Offset kViewProjJittered{ { 391664 }, { 513713 } };    // bool 0x141e103a0: WorldViewProj uses the jittered view-projection
		inline constexpr Engine::Offset kSunDir{ { 415113 }, { 528168 } };              // float[4] 0x143233640
		inline constexpr Engine::Offset kSunColor{ { 415117 }, { 528172 } };            // float[4] 0x143233650
		inline constexpr Engine::Offset kWaterLighting{ { 414848 }, { 527901 } };       // float[4] 0x143232d18: multiplies the water colours
		inline constexpr Engine::Offset kDefaultFogColor{ { 410515 }, { 523935 } };     // float[3] 0x1430135f0: the fog colours without a fog property
		inline constexpr Engine::Offset kSsrIntensity{ { 391666 }, { 513715 } };        // float 0x141e103b0: SSRParams.x while SSR is on
		inline constexpr Engine::Offset kSsrBlur{ { 391669 }, { 513717 } };             // float 0x141e103c8: SSRParams.y
		inline constexpr Engine::Offset kSsrPerturbation{ { 391672 }, { 513719 } };     // float 0x141e103e0: SSRParams2.x
		inline constexpr Engine::Offset kDefaultLightColor{ { 388604 }, { 512012 } };   // float[4] 0x141e06460: LightColor of a light that does not affect water
		inline constexpr Engine::Offset kFlowmapSource{ { 414616 }, { 527694 } };     // NiPointer<NiSourceTexture>: SetupGeometry binds its view at t8
		inline constexpr Engine::Offset kFlowmapSize{ { 414596 }, { 527644 } };         // std::int32_t 0x1431d0e10 (Unified Water's gFlowMapSize)
		inline constexpr Engine::Offset kMeshFlowCellOffset{ { 415109 }, { 528164 } };  // float[2] 0x143233630 (Unified Water's gDisplacementMeshFlowCellOffset)
		inline constexpr Engine::Offset kDisplacementOffset{ { 415129 }, { 528184 } };  // float[4] 0x143233680 (Unified Water's gDisplacementCellTexCoordOffset)
		inline constexpr Engine::Offset kCameraUnderwater{ { 415111 }, { 528166 } };    // bool 0x143233638: TESWaterSystem::SetUnderwaterVariables writes it
		inline constexpr Engine::Offset kWaterEnabled{ { 391120 }, { 513342 } };        // bool 0x141e0e350: TESWaterSystem::Enable writes it
		inline constexpr Engine::Offset kLocalMapPasses{ { 414746 }, { 527793 } };      // bool 0x1431d1d30: GetRenderPasses takes the local map's path
		inline constexpr Engine::Offset kWaterLOD{ { 402322 }, { 516171 } };            // NiNode* 0x142f23e98: BGSTerrainManager's "WaterLOD" node
		inline constexpr Engine::Offset kReflectionTimer{ { 390953 }, { 513213 } };     // float 0x142033080: SetupMaterial's ReflectionColor.w
	}

	// The engine's variable indices, as BSWaterShader writes them through the bound shader's constant table (VS at +0x50 + i,
	// PS at +0x40 + i). ShaderCache.cpp gives Water.hlsl's names the same indices.
	enum class VsVariable : std::uint8_t
	{
		WorldViewProj,
		World,
		PreviousWorld,
		QPosAdjust,
		ObjectUV,
		NormalsScroll0,
		NormalsScroll1,
		NormalsScale,
		VSFogParam,
		VSFogNearColor,
		VSFogFarColor,
		CellTexCoordOffset,
		Count
	};

	enum class PsVariable : std::uint8_t
	{
		TextureProj,
		ShallowColor,
		DeepColor,
		ReflectionColor,
		FresnelRI,
		BlendRadius,
		PosAdjust,
		ReflectPlane,
		CameraDataWater,
		ProjData,
		VarAmounts,
		FogParam,
		FogNearColor,
		FogFarColor,
		SunDir,
		SunColor,
		NumLights,  // not in Water.hlsl: its table entry is 0, so the engine's write lands on PS b2's first float
		LightPos,
		LightColor,
		WaterParams,
		DepthControl,
		SSRParams,
		SSRParams2,
		NormalsAmplitude,
		VPOSOffset,
		Count
	};

	/** @brief Where a variable sits in Water.hlsl's packoffsets: its group (b0-b2), first row and row count. */
	struct Placement
	{
		std::uint8_t group = 0;
		std::uint8_t row = 0;
		std::uint8_t rows = 0;
		bool present = true;  // false: the D3D11 shader has no such variable
	};
	Placement PlacementOf(VsVariable a_variable);
	Placement PlacementOf(PsVariable a_variable);
	/** @brief A variable's name in Water.hlsl. */
	std::string_view VsName(VsVariable a_variable);
	std::string_view PsName(PsVariable a_variable);

	/**
	 * @brief A bound shader's constant tables: each variable's first float in its group. CS's reflection gives a variable the
	 * shader lacks offset 0, so the engine's write to it lands on the group's first float.
	 */
	struct ConstantTables
	{
		std::array<std::int8_t, 20> vs{};
		std::array<std::int8_t, 64> ps{};
	};

	/** @brief One float4 row as the engine writes it. written has a bit per component: the others keep whatever the buffer held. */
	struct Row
	{
		std::array<float, 4> v{};
		std::uint8_t written = 0;
	};

	/** @brief SetupTechnique's switch: the raw descriptor of a pass id. */
	std::uint32_t RawDescriptor(std::uint32_t a_passEnum);
	/** @brief The per-frame engine state the setup functions read. Captured once a frame on the render thread. */
	struct FrameInputs
	{
		std::uint32_t frame = 0;
		// RendererShadowState
		std::array<float, 3> posAdjust{};
		std::array<float, 3> previousPosAdjust{};
		std::array<float, 16> viewProj{};  // the jittered view-projection or the unjittered one, as kViewProjJittered picks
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
		std::array<float, 4> defaultLightColor{};
		// Flowmap globals as the engine holds them. Unified Water rewrites the first two per draw (unifiedWater below).
		std::int32_t flowmapSize = 0;
		std::array<float, 2> meshFlowCellOffset{};
		std::array<float, 4> displacementOffset{};
		// BGSTerrainManager's "WaterLOD" node, which vanilla LOD water and Unified Water's tiles hang under
		const RE::NiAVObject* waterLodRoot = nullptr;
		// The main camera accumulator's eye position (ReflectPlane.w)
		std::array<float, 3> eyePosition{};
		// GetRenderPasses' globals and the surface's target
		bool cameraUnderwater = false;
		bool waterEnabled = false;
		bool localMapPasses = false;
		bool rawWater = false;
		// CS's hooks
		bool linearLighting = false;  // Linear Lighting rewrites the colours (WaterMaterialUpload, WaterGeometryUpload)
		struct Flowmap
		{
			bool active = false;  // Unified Water's SetupGeometry hook rewrites (UnifiedWater::GetFlowRewrite)
			std::int32_t width = 0, height = 0, offsetX = 0, offsetY = 0;
			bool operator==(const Flowmap&) const = default;
		} unifiedWater;
		bool physicalSkySampler = false;  // Physical Sky's ModifyWater replaces sampler s13
		bool cubemapFixInterior = false;  // the cubemap fix's interior test: TES's interior cell or the player's cell
		bool mapMenuOpen = false;         // the cubemap fix leaves the map menu alone
		bool operator==(const FrameInputs&) const = default;
	};

	/**
	* @brief The FrameInputs fields that are the game's (ReadGame), taken once per update in the snapshot capture after the
	* water update, so the render side reads none of them from the engine.
	*/
	struct GameBlock
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::WaterPort;
		FrameInputs inputs;
		bool operator==(const GameBlock&) const = default;
	};

	/** @brief Game thread: the snapshot capture of GameBlock. */
	void CaptureGame(Snapshot::Builder& a_builder);

	/**
	* @brief Render thread. The frame's FrameInputs: the game's fields from the adopted snapshot's GameBlock and the main view's from
	* the render side.
	*/
	FrameInputs CaptureFrame();

	/**
	* @brief The game half's FrameInputs, for the material rows: the game's fields from the snapshot being built (GameBlock) and CS's
	* hooks. The view's fields stay zero, since the render side owns the camera and the target size. Game thread.
	*/
	FrameInputs CaptureGameFrame();

	/** @brief SetupTechnique's rows, a frame row once the descriptor's Depth bit is known: VS b0 and PS b0. */
	struct TechniqueRows
	{
		Row qPosAdjust;                                           // VS b0 c0
		Row vposOffset, posAdjust, cameraData, sunDir, sunColor;  // PS b0 c0-c4. VPOSOffset only with the Depth bit
	};
	TechniqueRows EvaluateTechnique(std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/** @brief BSWaterShaderMaterial's bytes, as SetupMaterial reads them (0x180). */
	inline constexpr std::size_t kMaterialBytes = 0x180;
	using MaterialBytes = std::span<const std::byte, kMaterialBytes>;
	MaterialBytes BytesOf(const RE::BSWaterShaderMaterial& a_material);

	/**
	 * @brief SetupMaterial's rows: VS b1 and PS b1, then Linear Lighting's colour rewrite. The material record times the frame:
	 * the fog, the water lighting, the timer, the framebuffer range and SSR come from the frame.
	 */
	struct MaterialRow
	{
		std::array<Row, 6> vs;   // VSFogParam, VSFogNearColor, VSFogFarColor, NormalsScroll0, NormalsScroll1, NormalsScale
		std::array<Row, 14> ps;  // Water.hlsl's PS b1 rows c0-c13
	};
	MaterialRow EvaluateMaterial(MaterialBytes a_material, const FrameInputs& a_frame);

	/** @brief What SetupGeometry reads from the property and the geometry. Fixed per water shape until an engine write. */
	struct ObjectInputs
	{
		std::uint32_t waterFlags = 0;                             // BSWaterShaderProperty +0x88
		std::uint32_t stencilBit = 0;                             // +0x8C: the water type's stencil bit (2..0x80)
		std::int32_t cellX = 0, cellY = 0, flowX = 0, flowY = 0;  // +0x90..+0x9C as the property holds them
		std::array<float, 4> plane{};                             // +0xA0: normal and constant
		RE::NiTransform world;
		float localScale = 1.0f;
		std::uint32_t vertexDescLow = 0;  // the geometry's VertexDesc low word (+0x148)
	};
	ObjectInputs CaptureObject(const RE::BSWaterShaderProperty& a_property, const RE::BSGeometry& a_geometry);

	/** @brief The per-object values: ObjectUV and CellTexCoordOffset (VS b2 c12, c13), after Unified Water's rewrite. */
	struct ObjectRow
	{
		Row objectUV;
		Row cellTexCoordOffset;             // written only with the Flowmap bit; the displacement mesh's (Wading) is the frame's
		std::int32_t flowX = 0, flowY = 0;  // what the property holds after Unified Water's hook
		std::int32_t cellX = 0, cellY = 0;
		std::uint32_t stencilBit = 0;
	};
	ObjectRow EvaluateObject(const ObjectInputs& a_object, std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/**
	 * @brief CS's extra shader descriptor for a water draw, from the one CS's BeginTechnique hook leaves: WaterFlowmapAtlas set exactly
	 * when Unified Water's SetupGeometry hook rewrites the draw's ObjectUV and CellTexCoordOffset (a_frame.unifiedWater.active).
	 * The hook clears and sets the bit per engine draw, so the value CS's state holds is the last engine water draw's.
	 */
	std::uint32_t ExtraShaderDescriptor(std::uint32_t a_engine, const FrameInputs& a_frame);

	/** @brief SetupGeometry's object-by-frame rows: the matrices (VS b2 c0-c11, PS b2 c0-c3), ReflectPlane and ProjData. */
	struct GeometryRows
	{
		std::array<Row, 4> world, previousWorld, worldViewProj;
		std::array<Row, 4> textureProj;  // every technique but the light ones. TextureProj includes the object's world
		Row reflectPlane;                // xyz the property's plane, w its distance to the eye
		Row projData;                    // a frame value: the projection's [0][0] and [1][1]
	};
	GeometryRows EvaluateGeometry(const ObjectInputs& a_object, std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/** @brief A light pass's lights (PS b2 c6-c21), after Linear Lighting's colour rewrite. Empty for other techniques. */
	struct PassLights
	{
		float numLights = 0.0f;  // NumLights.x, which aliases PS b2's first float in CS's shader
		bool any = false;
		std::array<Row, 8> lightPos, lightColor;
	};
	PassLights EvaluateLights(const RE::BSRenderPass& a_pass, MaterialBytes a_material, std::uint32_t a_descriptor, const FrameInputs& a_frame);

	/**
	 * @brief The six groups in the latch's layout (Water.h kGroupRows), with each component's written bit. Written through
	 * a_tables in the engine's order, so a write to a variable the shader lacks lands where the engine's does.
	 */
	struct Constants
	{
		std::array<Row, kGroupRows[0]> vsTechnique;
		std::array<Row, kGroupRows[1]> vsMaterial;
		std::array<Row, kGroupRows[2]> vsGeometry;
		std::array<Row, kGroupRows[3]> psTechnique;
		std::array<Row, kGroupRows[4]> psMaterial;
		std::array<Row, kGroupRows[5]> psGeometry;
	};
	Constants Assemble(const TechniqueRows& a_technique, const MaterialRow& a_material, const ObjectRow& a_object, const GeometryRows& a_geometry,
		const PassLights& a_lights, const ConstantTables& a_tables);

	/** @brief DeriveRenderPasses (WaterPasses.h) of a shape in a frame. */
	RenderPasses DeriveRenderPasses(const ObjectInputs& a_object, std::uint32_t a_renderMode, std::uint32_t a_lightCount, const FrameInputs& a_frame);

	/** @brief The hooks that change what a water draw binds rather than its constants. */
	struct BindingRewrites
	{
		bool physicalSkySampler = false;  // Physical Sky binds its own sampler at s13 for the batch (SetupTechnique)
		bool nullReflectionCube = false;  // the cubemap fix unbinds t3 when it holds kREFLECTIONS (interiors, not the map menu)
	};
	BindingRewrites EvaluateBindingRewrites(const FrameInputs& a_frame);
}
