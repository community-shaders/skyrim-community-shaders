#pragma once

#include "RenderGraph/BufferRef.h"

// Menu scenes (docs/development/engine/menus.md): the local map (LocalMapRenderer::Render, SE 16094, AE 16335) with its fog of war, and
// a menu model's shadow, depth and colour passes (UI3DSceneManager::Render, SE 51855, AE 52727). In graph mode CS computes every draw
// from the scene graph, its lights and camera (MenuScenesNative.cpp). No engine render function runs, and a draw CS cannot compute is
// left out and logged. An ORG pass at the EngineDraws anchor draws each batch in draw order (MenuScenesDraws.cpp). Programs are ORG builds of
// Utility.hlsl, Lighting.hlsl, Effect.hlsl and Water.hlsl, with the world's CS features off.

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Snapshot/FrameCamera.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <winrt/base.h>

namespace DCLF::ShadowCameras
{
	struct Camera;
	struct Planes;
}

namespace org
{
	class RenderPass;
}

namespace SceneRenderer::Api
{
	class PassContext;
	class ViewPointContext;
}

namespace DCLF::Features::MenuViews::Scenes
{
	enum class View : std::uint8_t
	{
		LocalMap,     // the local map's land and objects (LocalMapRenderer::Render's first SubmitAccumulator)
		LocalMapFog,  // its fog of war (the second, render mode 0x13)
		MenuDepth,    // a menu model's depth pass (UI3DSceneManager::Render's StartAccumulating, with keepDepth)
		MenuColour,   // its colour pass (UI3DSceneManager::Render's SubmitAccumulator)
		MenuShadow,   // the loading screen model's shadow maps (UI3DSceneManager::Render's call that renders its shadow lights)
		// The world's membrane passes (the main pass's membrane group, FUN_1414b3d50): enchantment glows, hit shaders, Detect Life. CS
		// computes them too (Native::RenderWorldMembranes), because DCLF's objects never reach the engine's accumulator.
		WorldMembrane,
		// The same passes on the first-person arms and what they hold, between first person's opaque and blended draws (the first-person
		// accumulator's membrane group). A pass of DCLF's first-person colour epoch draws them, so this view has no client of its own.
		FirstPersonMembrane,
		Count
	};

	/**
	 * @brief How many times a frame a menu's 3D scene can be drawn, in call order among the movies. The UI stage has a step for each
	 * (RecipeTable.h). The game draws one; plugins draw more, such as a character under the movie and the item over it.
	 */
	inline constexpr std::uint32_t kMenuScenePlaces = 3;

	/** @brief Whether a_view draws scene objects into the game's world, not a menu's own scene. */
	constexpr bool DrawsInWorld(View a_view) { return a_view == View::WorldMembrane || a_view == View::FirstPersonMembrane; }

	/** @brief The view's name for logs and client ids. */
	const char* NameOf(View a_view);

	/** @brief RE::RENDER_TARGET values the batches draw into. */
	inline constexpr std::int32_t kFramebufferTarget = 0;        // kFRAMEBUFFER: the interface's target (Engine::UiTargets)
	inline constexpr std::int32_t kMainTarget = 1;               // kMAIN
	inline constexpr std::int32_t kNormalTaaMaskTarget = 4;      // kNORMAL_TAAMASK_SSRMASK
	inline constexpr std::int32_t kNormalTaaMaskSwapTarget = 5;  // kNORMAL_TAAMASK_SSRMASK_SWAP
	inline constexpr std::int32_t kMotionVectorTarget = 7;       // kMOTION_VECTOR
	inline constexpr std::int32_t kLocalMapSwapTarget = 17;      // kLOCAL_MAP_SWAP
	/** @brief No engine target: what kFramebufferTarget stands for while HDR is on, HDR Display's UI texture. */
	inline constexpr std::int32_t kHdrUiTarget = 0x10000;

	/** @brief The colour targets a view's client imports. Empty for none. */
	std::span<const std::int32_t> TargetsOf(View a_view);

	/** @brief The most colour targets a draw writes: RT0, motion vectors and the TAA mask. */
	inline constexpr std::uint32_t kMaxColours = 3;

	inline constexpr std::uint32_t kUtilitySlots = 8;

	using Kind = GpuTextures::ViewKind;

	/** @brief Each Utility slot's declared dimension. The shadow maps (t3, t4, t6) are arrays. */
	constexpr Kind UtilitySlotKind(std::uint32_t a_slot)
	{
		return a_slot == 3 || a_slot == 4 || a_slot == 6 ? Kind::Texture2DArray : Kind::Texture2D;
	}

	inline constexpr std::uint32_t kVSTechniqueRows = 2;
	inline constexpr std::uint32_t kVSMaterialRows = 1;
	inline constexpr std::uint32_t kVSGeometryRows = 8;
	inline constexpr std::uint32_t kPSMaterialRows = 2;
	inline constexpr std::uint32_t kPSGeometryRows = 4;

	/** @brief UtilityOrgSceneDraw in Utility.hlsl, 384 bytes. */
	struct UtilitySceneConstants
	{
		float vsTechnique[kVSTechniqueRows][4];
		float vsMaterial[kVSMaterialRows][4];
		float vsGeometry[kVSGeometryRows][4];
		float psMaterial[kPSMaterialRows][4];
		float psGeometry[kPSGeometryRows][4];
		float alphaTestRef;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t padding;
		std::uint32_t textures[kUtilitySlots];
		std::uint32_t samplers[kUtilitySlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];
		std::uint32_t padding2[2];
	};
	static_assert(sizeof(UtilitySceneConstants) == 384 && sizeof(UtilitySceneConstants) % 16 == 0, "UtilityOrgSceneDraw's layout");

	inline constexpr std::uint32_t kLightingVSTechniqueRows = 4;
	inline constexpr std::uint32_t kLightingVSMaterialRows = 3;
	inline constexpr std::uint32_t kLightingVSGeometryRows = 15;
	inline constexpr std::uint32_t kLightingPSTechniqueRows = 3;
	inline constexpr std::uint32_t kLightingPSMaterialRows = 18;
	inline constexpr std::uint32_t kLightingPSGeometryRows = 30;
	inline constexpr std::uint32_t kLightingSlots = 16;

	/**
	 * @brief The Lighting program variant that keeps Linear Lighting's pipeline (LIGHTING_ORG_LINEAR), for the menu models, as plain D3D11
	 * draws them. The local map's land takes the plain one, in the engine's own units: its target stores the shader's output.
	 */
	inline constexpr std::uint32_t kLightingLinearVariant = 1;
	/** @brief The linear variant writing alpha 1 (LIGHTING_ORG_OPAQUE), for a menu model's unblended draws into HDR's UI texture. */
	inline constexpr std::uint32_t kLightingOpaqueVariant = 2;

	/** @brief LightingOrgDraw in Lighting.hlsl, 1376 bytes. */
	struct LightingSceneConstants
	{
		float vsTechnique[kLightingVSTechniqueRows][4];
		float vsMaterial[kLightingVSMaterialRows][4];
		float vsGeometry[kLightingVSGeometryRows][4];
		float psTechnique[kLightingPSTechniqueRows][4];
		float psMaterial[kLightingPSMaterialRows][4];
		float psGeometry[kLightingPSGeometryRows][4];
		std::uint32_t descriptors[4];  // CS's permutation block: vertex, pixel, extra and extra feature descriptors
		float effectRadius;
		std::uint32_t baseTextureIsWorking;
		std::uint32_t renderToUI;
		float alphaTestRef;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t nullTexture;
		std::uint32_t positionsOffset;  // a dynamic shape's positions in the latch, from these constants (PlacePositions)
		std::uint32_t textures[kLightingSlots];
		std::uint32_t samplers[kLightingSlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];
		std::uint32_t padding2[2];
	};
	static_assert(sizeof(LightingSceneConstants) == 1376 && sizeof(LightingSceneConstants) % 16 == 0, "LightingOrgDraw's layout");

	inline constexpr std::uint32_t kEffectVSTechniqueRows = 3;
	inline constexpr std::uint32_t kEffectVSMaterialRows = 3;
	inline constexpr std::uint32_t kEffectVSGeometryRows = 15;
	inline constexpr std::uint32_t kEffectPSTechniqueRows = 2;
	inline constexpr std::uint32_t kEffectPSMaterialRows = 3;
	inline constexpr std::uint32_t kEffectPSGeometryRows = 12;
	inline constexpr std::uint32_t kEffectSlots = 8;
	/** @brief The slots Effect.hlsl declares. The rest are latched as null views. */
	inline constexpr std::uint32_t kEffectSlotsRead = 5;

	/** @brief EffectOrgDraw in Effect.hlsl, 752 bytes. */
	struct EffectSceneConstants
	{
		float vsTechnique[kEffectVSTechniqueRows][4];
		float vsMaterial[kEffectVSMaterialRows][4];
		float vsGeometry[kEffectVSGeometryRows][4];
		float psTechnique[kEffectPSTechniqueRows][4];
		float psMaterial[kEffectPSMaterialRows][4];
		float psGeometry[kEffectPSGeometryRows][4];
		std::uint32_t descriptors[4];
		float effectRadius;
		std::uint32_t baseTextureIsWorking;
		std::uint32_t renderToUI;
		float alphaTestRef;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t nullTexture;
		std::uint32_t positionsOffset;  // a dynamic shape's positions in the latch, from these constants (PlacePositions)
		std::uint32_t textures[kEffectSlots];
		std::uint32_t samplers[kEffectSlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];
		std::uint32_t pad1[2];
	};
	static_assert(sizeof(EffectSceneConstants) == 752 && sizeof(EffectSceneConstants) % 16 == 0, "EffectOrgDraw's layout");
	/** @brief ProgramKey::variant of an Effect draw that reads a scene object's placement and palettes by slot (EFFECT_ORG_OBJECT_ROWS). */
	inline constexpr std::uint32_t kEffectObjectRowsVariant = 1;
	/** @brief ProgramKey::variant of a menu model's unblended Effect draw into HDR's UI texture: alpha 1 (EFFECT_ORG_OPAQUE). */
	inline constexpr std::uint32_t kEffectOpaqueVariant = 2;
	/**
	 * @brief Where such a draw finds its object, in place of vsGeometry's World and PreviousWorld: the frame values the object's own
	 * draws read. Only a view whose client declares those reads may use it (ReadsObjectRows).
	 */
	struct EffectObjectRows
	{
		std::uint32_t placements = 0, palettes = 0;  // heap indices (FrameValues::PlacementsIndex, PalettesIndex)
		std::uint32_t slot = 0;
		std::uint32_t paletteRows = 0;                          // 0 for an object without a skin
		std::uint32_t currentPalette = 0, previousPalette = 0;  // their first rows (PaletteRowsOf)
		std::uint32_t pad[2]{};
	};
	static_assert(sizeof(EffectObjectRows) == 32, "EffectOrgDraw's ObjectRows and ObjectPalettes");
	/** @brief A TEXCOORD_INDEX draw's indexed texture coordinates (VS b11), latched right after its constants. */
	inline constexpr std::uint32_t kEffectIndexedTexCoordRows = 128;
	inline constexpr std::uint32_t kEffectIndexedTexCoordBytes = kEffectIndexedTexCoordRows * 16;

	/** @brief FrameBuffer (b12) c0-c44 as the draw had it bound, latched with the draw. */
	inline constexpr std::uint32_t kFrameRows = 45;
	inline constexpr std::uint32_t kFrameBytes = kFrameRows * 16;

	/** @brief A skinned draw's palettes for ORG_LATCHED_BONES: previous frame's (VS b9), then this one's (b10). */
	inline constexpr std::uint32_t kPaletteRows = 240;
	inline constexpr std::uint32_t kBonesBytes = 2 * kPaletteRows * 16;

	/** @brief The engine renders at most four of a scene's shadow lights. */
	inline constexpr std::uint32_t kMaxShadowSlices = 4;

	enum class Shader : std::uint8_t
	{
		Utility,
		Lighting,
		Effect,
		Water,
	};

	struct Draw
	{
		Shader shader = Shader::Utility;
		Family::ProgramKey key;
		std::shared_ptr<const void> program;              // the RasterProgram (MenuScenesDraws.cpp)
		std::array<std::uint8_t, kMaxColours> colours{};  // indices into the view's imports (TargetsOf)
		std::uint32_t colourCount = 0;
		bool intoHdrUi = false;         // its first target is HDR's UI texture, whose alpha says how much of the scene is hidden
		std::uint32_t latchOffset = 0;  // its constants in the run's latch
		std::uint32_t bonesOffset = 0;  // its palettes in the run's latch (a skinned draw's; 0 otherwise, never read)
		std::uint32_t frameOffset = 0;  // its FrameBuffer rows in the run's latch
		std::uint32_t positionsAt = ~0u;  // a dynamic shape's positions in the run's latch, ~0u for other shapes
		std::uint32_t stencilRef = 0;
		std::uint32_t indexCount = 0;
		std::uint32_t depthSlice = 0;  // the slice of the view's depth target it draws into
		Family::Viewport viewport;
	};

	/** @brief A batch's draws and their latched bytes. */
	struct Run
	{
		View view = View::LocalMap;
		std::vector<Draw> draws;
		std::vector<std::byte> latch;  // every draw's constants and palettes, written into the client's storage at the run's commit
		Family::Owners owners;         // the textures' imports and the buffers' leases

		/** @brief The offset the next Append gives. */
		std::size_t NextOffset() const { return (latch.size() + 15) & ~std::size_t{ 15 }; }
		/** @brief Appends a_bytes to the latch, 16-byte aligned. Returns the offset. */
		std::uint32_t Append(std::span<const std::byte> a_bytes)
		{
			const std::size_t offset = NextOffset();
			latch.resize(offset + a_bytes.size());
			std::copy(a_bytes.begin(), a_bytes.end(), latch.begin() + static_cast<std::ptrdiff_t>(offset));
			return static_cast<std::uint32_t>(offset);
		}
	};

	/** @brief The stage whose step holds a_view's client: the world stage for the world's membranes, the UI stage for the rest. */
	std::uint32_t SegmentOf(View a_view);

	/** @brief Whether a_view's passes declare the frame values (FrameValues::DeclareReadsBySlot), so its draws may name scene objects (EffectObjectRows). */
	bool ReadsObjectRows(View a_view);

	/**
	 * @brief The native menu scenes (MenuScenesNative.cpp): a menu scene's draws computed by CS from the menu's scene graph, lights and
	 * camera, with DCLF's ports. No engine setup function runs.
	 */
	namespace Native
	{
		/** @brief The menu scene's camera last rendered, for its previous-frame rows. */
		struct PreviousCamera
		{
			bool valid = false;
			Snapshot::FrameCamera::Previous camera;
		};

		/** @brief What a menu render's draws are computed from, read once at the render. */
		struct Inputs
		{
			RE::NiPoint3 eye{}, previousEye{};
			const RE::ShadowSceneNode* sceneNode = nullptr;
			TechniqueInputs technique;
			GeometryPort::PipelineFrame pipeline;
			MaterialPort::MaterialFrame material;
			Snapshot::CameraView camera;
			Snapshot::FrameCamera::Previous previous;
			bool havePrevious = false;
			bool shadowMaps = false;  // the render renders shadow maps (scheme 4 with a depth pass): shadow lights add their descriptor bits
			bool closestPoint = false;  // the colour accumulator sorts by closest point (SortsByClosestPoint), which moves the blended groups' bias mode
			// The local map's draws (SampleLocalMapInputs), lit in the engine's own units: no previous camera (FrameBuffer c16-c19 and c41 zero, PreviousWorld from a zero
			// eye), the sun as the only light, and the land's descriptor bits as the engine's local map passes carry them.
			bool localMap = false;
			// A view of the world (DrawsInWorld): the FrameBuffer (b12) rows its objects' own draws read, which must outlive the call, and
			// their viewport, with no depth bias in its range.
			std::span<const std::byte> frameBlock;
			Family::Viewport viewport;
			// The scene node's shadow lights' dimmers as MistMenu's shadow render sets them (ShadowLightDimmers); empty outside scheme 4.
			std::vector<std::pair<const RE::BSLight*, float>> shadowDimmers;
		};
		Inputs SampleInputs(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, const PreviousCamera& a_previous, bool a_shadowMaps);
		/** @brief The inputs a scene node and a camera give, with a_hdrOverride the ImageSpace HDR row to light by (null: the current data's). */
		Inputs SampleSceneInputs(const RE::ShadowSceneNode* a_sceneNode, const RE::NiCamera& a_camera, const PreviousCamera& a_previous, const float* a_hdrOverride,
			GeometryPort::Units a_units = GeometryPort::Units::Scene);

		/**
		 * @brief A root of the local map's culls. A cell's node children (FUN_140243ea0) are culled by the frustum (cull mode 3) from their
		 * children down, shown whatever their hidden flag and their stale bound. The other roots take the local map process's own mode,
		 * which keeps every object outside hidden subtrees (observed: ObjectLODRoot's whole contents and every fog of war tile draw).
		 */
		struct LocalMapRoot
		{
			RE::NiAVObject* object = nullptr;
			bool cell = false;
		};

		/** @brief What LocalMapRenderer::Render (AE 16335, SE 16094) draws from: its camera, its roots, the fog of war's root. */
		struct LocalMapScene
		{
			RE::NiCamera* camera = nullptr;
			RE::NiAVObject* fogRoot = nullptr;  // renderer +0x30358, culled into the fog of war batch
			bool fogOfWar = false;              // the global AE 0x141fd6f46: the fog of war batch runs
			bool water = false;                 // water draws: an exterior that is not a small world (the render's 0x142033510)
			std::vector<LocalMapRoot> roots;    // the land and objects batch's
		};
		/** @brief The local map's camera and roots, read from the renderer and the loaded cells as its render reads them. */
		LocalMapScene CollectLocalMap(const void* a_renderer);

		/**
		 * @brief The geometry the local map's culls keep: under a cell root the frustum (cull mode 3, no multibounds) by DCLF's SIMD sphere
		 * cull over each level, elsewhere everything; hidden objects are left out, a switch node gives its active child, a billboard turns
		 * to the camera.
		 */
		void LocalMapVisible(std::span<const LocalMapRoot> a_roots, const RE::NiCamera& a_camera, std::vector<RE::BSGeometry*>& a_out);

		/** @brief The pass a visible geometry makes in a local map batch. */
		enum class LocalMapPass : std::uint8_t
		{
			None,
			Utility,  // a Lighting property's base texture (render mode 0x12) or fog of war (0x13) Utility pass
			Land,     // a landscape Lighting property's own Lighting passes
			Water,    // BSWaterShader's local map pass (technique LOD)
			Tree,     // BSDistantTreeShader's colour pass
		};
		LocalMapPass LocalMapPassOf(const RE::BSGeometry& a_geometry, View a_view, bool a_water);

		/**
		 * @brief The render's tree detail while it lives: each loaded tree's LOD switch shows child 1 (FUN_140438580(BSTreeManager, 1)).
		 * The switches get their children back at its end, since a plugin's map is copied while the world is played.
		 */
		class LocalMapTreeDetail
		{
		public:
			LocalMapTreeDetail();
			~LocalMapTreeDetail();
			LocalMapTreeDetail(const LocalMapTreeDetail&) = delete;
			LocalMapTreeDetail& operator=(const LocalMapTreeDetail&) = delete;

		private:
			std::vector<std::pair<std::int32_t*, std::int32_t>> changed;  // a switch's index, and what it was
		};

		/** @brief The inputs of the local map's Lighting draws: the world's scene node and the local map camera, with no previous camera. */
		Inputs SampleLocalMapInputs(const RE::NiCamera& a_camera);

		/**
		 * @brief The water port's frame inputs as BSWaterShader sees them in the local map's render (AE 0x140242e00): the local map camera's
		 * posAdjust, matrices and planes, no previous camera, the accumulator's zero eye, render mode 0x12 with the local map's pass branch,
		 * no raw water target.
		 */
		Water::Port::FrameInputs SampleLocalMapWater(const Inputs& a_in, bool a_water);

		/** @brief The FrameBuffer (VS_PerFrame, b12) rows SetCameraData writes for the menu camera. */
		void FrameRows(const Inputs& a_in, float (*a_out)[4]);
		/** @brief FrameBuffer rows for a camera's row-major matrices and posAdjust: no previous camera, the frame's ratios. */
		void CameraFrameRows(const std::array<float, 16>& a_view, const std::array<float, 16>& a_proj, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye,
			float (*a_out)[4]);

		/** @brief An Effect draw's constants, descriptors and material record. */
		struct EffectResult
		{
			EffectSceneConstants constants{};
			std::uint32_t pass = 0, vertex = 0, pixel = 0, rawPixel = 0;
			MaterialRecord record{};
		};

		/**
		 * @brief What an Effect property's draw reads of its geometry (EffectFactsOf). A menu scene reads them where its scene is written,
		 * and the sky's game half copies them into the frame ticket.
		 */
		struct EffectFacts
		{
			std::uint32_t pass = 0, vertex = 0, pixel = 0, rawPixel = 0;  // the pass and shader descriptors
			MaterialPort::MaterialSnapshot material;
			float softFalloffDepth = 0.0f;  // the material's
			RE::NiColor emittance{ 1.0f, 1.0f, 1.0f };
			float alpha = 1.0f;  // the property's
			RE::NiTransform world, previousWorld;
			RE::NiPoint3 modelCentre{};  // the model bound's centre
			bool particles = false;      // a particle system's quads
			// The geometry, for what is read only where the scene is written: a lit pass's lights, weapon blood's alpha property, a
			// particle system's quads. Null in a copy, which refuses those passes.
			const RE::BSGeometry* live = nullptr;
		};
		/**
		 * @brief Reads a_geometry's Effect facts, with the world's descriptors or, for a_skyObject, a sky object's
		 * (Effects::DeriveSkyEffectDescriptors). False, with why, when it has no pass or its material has no port. Reads the engine.
		 */
		bool EffectFactsOf(const RE::BSGeometry& a_geometry, bool a_skyObject, EffectFacts& a_out, std::string& a_why);
		/**
		 * @brief The Effect draw a_facts make as BSEffectShader's Setup functions would bind it, World and PreviousWorld less a_in's eyes.
		 * False, with why, for a variant it does not draw. a_why starts with "no shader" while CS's shader cache has not compiled the shaders.
		 */
		bool ComputeEffect(const Inputs& a_in, const EffectFacts& a_facts, EffectResult& a_out, std::string& a_why);

		/** @brief What a draw needs besides its constants: the states the engine's batch leaves for it. */
		struct DrawState
		{
			std::uint32_t blend = 0, write = 1, depth = 3, cull = 1, depthBias = 0;
			std::uint32_t stencil = 2, stencilRef = 0xff;  // the colour pass writes stencil bit 0 everywhere it draws
			float alphaRef = 0.0f;
		};
		/** @brief A menu draw's viewport: the target's, with the depth range 0..1 less its depth bias mode's offset. */
		Family::Viewport MenuViewport(std::int32_t a_target, const DrawState& a_state);

		/**
		 * @brief A TriShape's buffers, held, so a draw can be made of them without reading its geometry. Without buffers, or for another
		 * kind of geometry, they are null.
		 */
		struct ShapeFacts
		{
			winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
			std::uint64_t vertexDesc = 0;
			std::uint32_t triangles = 0;
			bool triShape = false;
		};
		/** @brief Reads a_geometry's buffers. A capture point. */
		ShapeFacts ShapeFactsOf(const RE::BSGeometry& a_geometry);

		/** @brief A draw's lights as GetRenderPasses gives a menu pass: the scene node's sun, its shadow lights, then its point lights. */
		struct Lights
		{
			std::array<RE::BSLight*, 16> lights{};
			std::uint32_t count = 0;
			std::uint32_t shadow = 0;
		};

		/**
		 * @brief What a Lighting property's draw reads of its geometry. A menu scene reads them where its scene is written and draws at
		 * once. The local map's game half copies them, and whoever keeps the copy holds the views it names.
		 */
		struct LightingFacts
		{
			std::uint32_t pass = 0, vertex = 0, pixel = 0, rawPixel = 0;  // the pass and shader descriptors
			MaterialPort::MaterialSnapshot material;
			MaterialPort::TextureOwners materialOwners;
			RE::NiTransform world, previousWorld;
			BindlessShading shading{};
			float radius = 0.0f;           // the world bound's
			bool hairNormalFlow = false;   // Hair Specular's flow map
			bool waterReflection = false;  // the diffuse is the water reflection target
			ID3D11ShaderResourceView* heightMap = nullptr;  // the local map's: the graphics state's default height map
			// Only read where the scene is written: the local map's land has the sun alone, whose light row is empty.
			Lights lights;
			DrawState state;  // the caller's
		};
		/** @brief Reads a_geometry's Lighting facts but the state. False, with why, when it has no pass or its material has no port. A capture point. */
		bool LightingFactsOf(const Inputs& a_in, const RE::BSGeometry& a_geometry, LightingFacts& a_out, std::string& a_why);

		/** @brief The states of a land draw of the local map, which tests no stencil (its render leaves stencil mode 0). A capture point. */
		DrawState LandStateOf(const RE::BSGeometry& a_geometry);

		/** @brief What a local map water draw reads of its geometry. Whoever keeps it holds the view. */
		struct WaterFacts
		{
			Water::Port::ObjectInputs object;
			std::array<std::byte, Water::Port::kMaterialBytes> material{};
			ID3D11ShaderResourceView* normals = nullptr;  // the first normal map, or the white texture
		};
		/** @brief Reads a_geometry's water facts. False, with why, when it is no water shape. A capture point. */
		bool WaterFactsOf(const RE::BSGeometry& a_geometry, WaterFacts& a_out, std::string& a_why);

		/** @brief A local map water draw: the latch rows, descriptors, states and the normal map LOD reads. */
		struct WaterResult
		{
			Water::DrawConstants constants{};
			std::uint32_t descriptor = 0, vertex = 0, pixel = 0;
			DrawState state;
			struct Slot
			{
				ID3D11ShaderResourceView* view = nullptr;
				std::uint32_t address = 0, filter = 0;
			};
			Slot normals;  // t4
			const RE::BSShader* shader = nullptr;
			std::uint64_t vertexDesc = 0;  // CS's vertex shader's input description
		};
		/** @brief The engine's water shader object (GetRenderPasses' pass shader). Null before the engine makes it. */
		RE::BSShader* WaterShader();
		/**
		 * @brief The water pass a_facts make in the local map (BSWaterShaderProperty::GetRenderPasses' local map branch, AE 0x1414c02e0),
		 * with BSWaterShader's Setup functions through the water port. False, with why, when it cannot.
		 */
		bool ComputeWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, WaterResult& a_out, std::string& a_why);

		/** @brief One pass of a menu scene in draw order: a geometry's own pass, or the membrane pass its Lighting property adds. */
		struct ScenePass
		{
			RE::BSGeometry* geometry = nullptr;
			bool membrane = false;
		};
		/**
		 * @brief A menu root's visible passes in draw order: the batches' in scene order, the opaque decals, the blended decals (each decal
		 * group in reverse scene order), the membrane group, then the blended list sorted far to near.
		 */
		void SceneGeometry(RE::NiAVObject* a_root, const RE::NiCamera& a_camera, bool a_closestPoint, std::vector<ScenePass>& a_out);
		/** @brief Whether the menu's colour accumulator sorts its blended list by each bound's closest point. */
		bool SortsByClosestPoint(const RE::UI3DSceneManager& a_manager);

		/** @brief What a Utility draw of a menu model is drawn for: the depth pass with the menu camera, or a shadow light's map. */
		struct UtilityView
		{
			View view = View::MenuDepth;
			std::uint32_t renderMode = 0;              // the accumulator's render mode: the technique's mode bits for a shadow map
			RE::NiPoint3 eye{};                        // the camera's eye, SetCameraData's posAdjust
			std::array<float, 2> parabola{};           // ParabolaParam for a paraboloid's map: 1 / radius, and 1 or -1 by hemisphere
			std::uint32_t slice = 0;                   // the shadow map slice it draws into
			std::uint32_t textureTransformBuffer = 0;  // the material's TexcoordOffset buffer (MaterialFrame)
			Family::Viewport viewport;
			float frame[kFrameRows][4]{};  // FrameBuffer (b12) as SetCameraData writes it for the camera
		};

		/** @brief A Utility draw as BSUtilityShader's Setup functions would bind it: its rows, technique, states, t0. */
		struct UtilityResult
		{
			UtilitySceneConstants constants{};
			std::uint32_t technique = 0, vertex = 0;
			DrawState state;
			bool textured = false;                        // a draw that samples its diffuse, t0
			ID3D11ShaderResourceView* texture = nullptr;  // t0's view. Whoever keeps the result holds it
			std::uint32_t address = 0, filter = 0;
		};
		/**
		 * @brief The Utility pass a_geometry registers into a_view's accumulator (GetRenderPasses in the depth or shadow map render mode),
		 * with its constants (BSUtilityShader::SetupTechnique AE 0x1414fa160, SetupMaterial 0x1414faa60, SetupGeometry 0x1414fae40). It
		 * reads the geometry, and of a_view neither the viewport nor the FrameBuffer rows. False with an empty a_why when the geometry
		 * has no pass there; false with a_why when CS cannot compute it. A capture point.
		 */
		bool ComputeUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, UtilityResult& a_out, std::string& a_why);

		/**
		 * @brief Appends a_geometry's Utility draw in a_view to a_run (none when it has no pass there). Null when added or when it has none,
		 * else why not; LeftOut tells the reasons that leave a draw out of this render only.
		 */
		const char* AddUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, Run& a_run, std::string& a_detail);
		/** @brief AddUtility from a copy: a_result, which ComputeUtility gave for a view of the same camera, and its shape. Reads no geometry. */
		const char* AddUtility(const UtilityView& a_view, const UtilityResult& a_result, const ShapeFacts& a_shape, Run& a_run, std::string& a_detail);
		/** @brief Appends a land draw of the local map from its copied facts. a_frame is the run's FrameBuffer rows' offset, ~0u for none yet. */
		const char* AddLand(const Inputs& a_in, const LightingFacts& a_facts, const ShapeFacts& a_shape, Run& a_run, std::uint32_t& a_frame, std::string& a_detail);
		/** @brief Appends a water draw of the local map (ComputeWater) from its copied facts, with the local map camera's FrameBuffer rows. */
		const char* AddWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, const ShapeFacts& a_shape, const UtilityView& a_view, Run& a_run,
			std::string& a_detail);
		/** @brief Whether a draw's refusal only leaves it out of this render: a program still building, no buffers yet, a streaming texture. */
		bool LeftOut(const char* a_why);
		/**
		 * @brief Whether a refused draw can be made later without anything else asking for it: its texture streams in, or its shader or
		 * program is being built. A shader that failed to compile is not waited for. a_detail is the refusal's.
		 */
		bool Waits(const char* a_why, const std::string& a_detail);
		/**
		 * @brief A draw's refusal: one that only leaves it out of this render (LeftOut) is logged when a_leftOut counts its
		 * first, any other is a warning once per reason. a_scene names the scene for the log, a_batch the draw's batch.
		 */
		void Refuse(const char* a_scene, std::string_view a_batch, const RE::BSGeometry& a_geometry, const char* a_why, const std::string& a_detail,
			std::uint64_t& a_leftOut);
		/** @brief Refuse, for a draw known by its geometry's name only. */
		void Refuse(const char* a_scene, std::string_view a_batch, const char* a_name, const char* a_why, const std::string& a_detail, std::uint64_t& a_leftOut);

		/** @brief FrameBuffer rows for a camera: SetCameraData's camera rows, no previous camera, the frame's ratios. */
		void UtilityFrameRows(const RE::NiCamera& a_camera, float (*a_out)[4]);
		void UtilityFrameRows(const ShadowCameras::Camera& a_matrices, float (*a_out)[4]);

		/**
		 * @brief A loading model's shadow lights, depth pass and shadow masks for a native render of scheme 4 with its depth pass, in
		 * UI3DSceneManager::Render's order (MenuScenesShadows.cpp): FUN_140973210's light loop by CS's ports (camera update, keep, mask
		 * index, scissor, Accumulate's bookkeeping, Render's targets, slices and light transforms) with each map drawn from the menu
		 * geometry, then the depth pass of a_passes (the colour pass's SceneGeometry) into kMAIN's depth, then the menu masks. Fatal when a
		 * draw CS cannot compute is met.
		 */
		void RenderShadowsAndDepth(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, RE::NiAVObject* a_root, const Inputs& a_in,
			std::span<const ScenePass> a_passes);

		/**
		 * @brief LocalMapRenderer::Render (AE 16335) by CS: the land and objects, their water and the fog of war computed from the
		 * scene (CollectLocalMap, LocalMapVisible) into kLOCAL_MAP_SWAP, then ISLocalMap staged into kLOCAL_MAP. No engine render function
		 * runs. It has two halves (MenuScenesLocalMapRender.cpp): the first copies all it reads of the engine, the second draws the copy.
		 * This runs both at once, for the map menu, whose render the UI stage calls where the scene can be read. Render owner.
		 */
		void RenderLocalMap(const void* a_renderer);
		/**
		 * @brief Native mode, LocalMapRenderer::Render for another plugin: the first half now, on the game thread. The copy goes to the
		 * render thread in the next frame ticket (TicketPart::LocalMap) and is drawn once, at the start of a UI stage. Of several asked
		 * for before that, the newest is drawn.
		 */
		void RequestLocalMap(const void* a_renderer);
		/** @brief At install: the ticket part of RequestLocalMap and its draw at the UI stage's start. */
		void RegisterLocalMapRequests();

		/** @brief The plugins' maps since start, and what their halves cost. */
		struct LocalMapCosts
		{
			std::uint64_t asked = 0, drawn = 0;
			std::uint64_t gameUs = 0, renderUs = 0;  // sums over the drawn ones
		};
		/** @brief Any thread. */
		LocalMapCosts PluginLocalMapCosts();
		/** @brief Render thread, at setup: queues the programs the local map's draws take, so its first render draws them all. */
		void QueueLocalMapPrograms();

		// Shared by the menu scenes' draws (MenuScenesNative.cpp) and the world membranes (MenuScenesMembranes.cpp).
		/**
		 * @brief What a membrane pass reads of its geometry: the geometry for its buffers, and the values the game changes, either read
		 * now (FactsOf) or copied by the game half (native, WorldMembraneCopy).
		 */
		struct MembraneFacts
		{
			const RE::BSGeometry* geometry = nullptr;  // its renderer data, skin partition buffers and name
			const RE::BSEffectShaderData* data = nullptr;
			const RE::NiTransform* world = nullptr;
			const RE::NiTransform* previousWorld = nullptr;
			float radius = 0.0f;      // the world bound's
			std::uint64_t flags = 0;  // the Lighting property's
			bool lighting = false;    // a Lighting property
			bool material = false;    // with a material
			const RE::NiBound* fadeBound = nullptr;  // the fade node's world bound, null without one
			const RE::NiTexture* normalTexture = nullptr;  // the material's
			const RE::NiTexture* diffuseTexture = nullptr;
			bool alpha = false;  // an alpha property
			std::uint16_t alphaFlags = 0;
			std::uint8_t alphaThreshold = 0;
			std::uint32_t partitions = ~0u;  // DrawnPartitions' mask; ~0u reads the geometry's
			// The scene object the pass covers, whose placement and palettes the vertex stage reads. Null: world, previousWorld and the
			// geometry's own palettes.
			const EffectObjectRows* object = nullptr;
			// The game half's buffers: the renderer data's at 0 for a shape with its own, else each partition's at its index.
			const Family::TriShape* const* shapes = nullptr;
			const std::uint32_t* triangles = nullptr;
			std::uint32_t shapeCount = 0;
			// The world pass's positions of a dynamic shape, which its vertex buffer does not hold. Its glow must lie on what that pass drew.
			std::uint32_t positionsAt = ~0u;  // where the run's latch holds them, ~0u for none
			bool AlphaTesting() const { return alpha && (alphaFlags & (1u << 9)); }
			bool AlphaBlending() const { return alpha && (alphaFlags & 1u); }
			RE::NiAlphaProperty::AlphaFunction Source() const { return static_cast<RE::NiAlphaProperty::AlphaFunction>((alphaFlags >> 1) & 0xF); }
			RE::NiAlphaProperty::AlphaFunction Destination() const { return static_cast<RE::NiAlphaProperty::AlphaFunction>((alphaFlags >> 5) & 0xF); }
		};

		/** @brief a_geometry's membrane facts, read now. */
		MembraneFacts FactsOf(const RE::BSGeometry& a_geometry);

		/**
		 * @brief The membrane pass descriptor BSLightingShaderProperty::GetRenderPasses (AE 0x1414adfb0) adds for a Lighting property with
		 * effect data (an enchantment glow), or 0 when it adds none.
		 */
		std::uint32_t MembranePassOf(const MembraneFacts& a_facts);

		std::uint32_t MembranePassOf(const RE::BSGeometry& a_geometry);

		/** @brief The reason a draw is left out while its program builds on the program service (the next session prebuilds it). */
		inline constexpr const char* kBuilding = "its program is still building";

		/** @brief A membrane whose object the world pass does not draw now, so there is nothing for its glow to lie on. */
		inline constexpr const char* kNotDrawn = "the scene does not draw its object now";

		/** @brief A dynamic shape the world pass does not draw yet, such as a head that has just loaded. */
		inline constexpr const char* kNoPositions = "the scene has no positions of its dynamic shape yet";

		/**
		 * @brief The skin partitions a skinned shape without renderer data of its own draws, a bit each (0 for a shape with its own). Such a
		 * shape, the book's pages for one, draws each partition's buffers as the engine's skinned draw does: the partitions row 3 draws
		 * (DCLF's world rule), every one with the whole skin's palette (the bone setter, AE 0x14150be30).
		 */
		std::uint32_t DrawnPartitions(const RE::BSGeometry& a_geometry);

		/** @brief DrawnPartitions, the game half's copy when a_facts holds one. */
		std::uint32_t DrawnPartitions(const RE::BSGeometry& a_geometry, const MembraneFacts* a_facts);

		/**
		 * @brief The draw's geometry by device address, and its index count. A skinned shape without renderer data draws partition
		 * a_partition (DrawnPartitions); ~0u takes its first drawn one. A skin whose palette update makes no matrices (a first-person hand
		 * on a loading model) is left out. A world membrane (a_facts) reads only the game half's buffers and the drawn palettes. A menu scene's draw
		 * reads its geometry: Render runs right after the root's update on the same thread, under the manager's lock, so the palette
		 * update and the partitions are read where the scene is written, as the engine's own render reads them.
		 */
		const char* AddGeometry(const RE::BSGeometry& a_geometry, std::uint64_t a_vertexDesc, Run& a_run, Draw& a_draw, RenderGraph::BufferRef& a_vertexRef,
			RenderGraph::BufferRef& a_indexRef, std::uint32_t* a_layout, std::uint32_t& a_stride, std::uint32_t& a_firstIndex, std::string& a_detail,
			std::uint32_t a_partition = ~0u, const MembraneFacts* a_facts = nullptr);

		/**
		 * @brief A Lighting property's membrane pass, in the membrane group (accumulation hint 3). The engine gave every observed menu
		 * membrane hint 3, its fade node's fade (0 for a menu model) notwithstanding. a_copied: the facts are the game half's copy, which
		 * the draw reads instead of the geometry's values.
		 */
		const char* AddMembrane(const Inputs& a_in, const MembraneFacts& a_facts, bool a_copied, bool a_closestPoint, const std::array<std::int32_t, kMaxColours>& a_targets,
			Run& a_run, std::uint32_t& a_frame, std::string& a_detail);

		/** @brief Whether a bound is outside the camera's frustum: a sphere is outside a plane when n.c - d < -r (ShadowCameras::Planes). */
		bool Outside(const RE::NiBound& a_bound, const ShadowCameras::Planes& a_planes);

		/**
		 * @brief The main pass's membrane group (FUN_1414b3d50, after the opaque pass and the deferred composite, before the water) in both
		 * graph modes: the membrane passes of the shader effects' targets (every ShaderReferenceEffect's attach root), computed as the menu
		 * scenes' membranes are, into kMAIN with its depth. Render thread, at Deferred::WorldOpaqueEnd's end. A membrane CS cannot compute
		 * is left out and logged once by reason.
		 */
		void RenderWorldMembranes();

		/**
		 * @brief The first-person view's membrane passes, computed from what its epochs draw with: the first-person camera and depth range,
		 * and the parts its set holds. Render thread, before its colour epoch is submitted (ViewPoint::EpochBefore); the epoch holds
		 * what they read.
		 */
		void RenderFirstPersonMembranes(const Api::ViewPointContext& a_context);

		/** @brief At install: the game half copies the world's and first person's membranes into the frame ticket (TicketPart::Membranes). */
		void RegisterMembranesCapture();

		/**
		 * @brief UI3DSceneManager::Render (AE 52727) by CS: its update half (lights, the root's update, the
		 * scene node's light update) as the engine runs it, then the colour pass CS builds from the scene graph into its own frame.
		 */
		DWORD Render(RE::UI3DSceneManager* a_manager, std::int32_t a_scheme, RE::NiCamera* a_camera, bool a_keepDepth);
	}

	namespace SceneDraws
	{
		/** @brief Makes the programs and clients. Main thread, at CS's setup. */
		void Setup();
		/** @brief Whether a_view's batch is taken now. A tap error when not. */
		bool CanTake(View a_view);
		/** @brief How a_view's client reads the published id a bound slot exports. */
		Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, one per shader. Null when it cannot be built. */
		std::shared_ptr<const void> UtilityProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		/** @brief a_building, when given, is set when null means the program is still building on the program service. */
		std::shared_ptr<const void> LightingProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		std::shared_ptr<const void> EffectProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		std::shared_ptr<const void> WaterProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		/** @brief The format of a_view's import a_index, or 0 without one. */
		std::uint32_t ColourFormat(View a_view, std::uint32_t a_index);
		std::uint32_t DepthFormat(View a_view);
		/** @brief Keeps a batch's imports and leases alive when it ran nothing. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs a_run's view at the anchor. True when submitted. */
		bool Submit(std::shared_ptr<Run> a_run);
		/**
		 * @brief Hands a run to its view's client, or keeps its imports alive when the client cannot take it now. True
		 * when submitted.
		 */
		bool Hand(std::shared_ptr<Run> a_run);

		/** @brief Graph build: the pass of the first-person colour epoch that draws the staged run. Null without the view's resources. */
		std::shared_ptr<org::RenderPass> MakeFirstPersonPass(const Api::PassContext& a_context);
		/**
		 * @brief Render thread, before the first-person colour epoch is submitted: a_run is what its commit takes, null for no draws.
		 * a_owners hold what it reads.
		 */
		void StageFirstPerson(std::shared_ptr<Run> a_run, std::vector<std::shared_ptr<const void>>& a_owners);
		/** @brief Inside the first-person colour epoch's commit: writes the staged run's latch and opens its draws, or draws nothing without one. */
		void CommitFirstPerson(const Api::ViewPointContext& a_context);
		std::string Status();
	}
}
