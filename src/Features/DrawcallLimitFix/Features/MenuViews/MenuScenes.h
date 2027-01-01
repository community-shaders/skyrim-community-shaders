#pragma once

#include "RenderGraph/BufferRef.h"

// Function addresses are AE 1.6.1170's.
// Menu scenes: the local map (LocalMapRenderer::Render, SE 16094, AE 16335) with its fog of war, and
// a menu model's shadow, depth and colour passes (UI3DSceneManager::Render, SE 51855, AE 52727). CS computes every draw
// from the scene graph, its lights and camera (MenuScenesNative.cpp). No engine render function runs, and a draw CS cannot compute is
// left out and logged. An ORG pass at the EngineDraws anchor draws each batch in draw order (MenuScenesDraws.cpp). Programs are ORG builds of
// Utility.hlsl, Lighting.hlsl, Effect.hlsl and Water.hlsl, with the world's CS features off.

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"
#include "Snapshot/FrameCamera.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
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
		// The world's membrane passes (the main pass's membrane group, AE 106587): enchantment glows, hit shaders, Detect Life. CS
		// computes them too (DrawWorldMembranes), because DCLF's objects never reach the engine's accumulator.
		WorldMembrane,
		// The same passes on the first-person arms and what they hold, between first person's opaque and blended draws (the first-person
		// accumulator's membrane group). A pass of DCLF's first-person colour epoch draws them, so this view has no client of its own.
		FirstPersonMembrane,
		// The world's membranes with a block-out texture, each after the holes that texture cuts into its host: after the water, right before
		// the forward epoch draws the hosts. First person's are at the end of its membranes.
		WorldBlockOut,
		Count
	};

	/**
	 * @brief How many times a frame a menu's 3D scene can be drawn, in call order among the movies. The UI stage has a step for each
	 * (RecipeTable.h). The game draws one; plugins draw more, such as a character under the movie and the item over it.
	 */
	inline constexpr std::uint32_t kMenuScenePlaces = 3;

	/** @brief Whether a_view draws scene objects into the game's world, not a menu's own scene. */
	constexpr bool DrawsInWorld(View a_view)
	{
		return a_view == View::WorldMembrane || a_view == View::FirstPersonMembrane || a_view == View::WorldBlockOut;
	}

	/** @brief The view's name for logs, client ids and the passes a graphics debugger shows. */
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
	 * @brief The Lighting program variant that keeps Linear Lighting's pipeline (LIGHTING_ORG_LINEAR), for the menu models.
	 * The local map's land takes the plain one, in the engine's own units: its target stores the shader's output.
	 */
	inline constexpr std::uint32_t kLightingLinearVariant = 1;
	/** @brief The linear variant writing alpha 1 (LIGHTING_ORG_OPAQUE), for a menu model's unblended draws into HDR's UI texture. */
	inline constexpr std::uint32_t kLightingOpaqueVariant = 2;

	/** @brief LightingOrgDraw in LightingOrgBindings.hlsli, 1376 bytes. */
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

	/**
	 * @brief What a menu model's Lighting draw latches right after LightingSceneConstants: the rest of LightingOrgDraw under
	 * LIGHTING_ORG_FEATURES, 240 bytes. Every index is valid. A texture the draw lacks is a null view of its kind.
	 */
	struct LightingFeatureConstants
	{
		float skinPerGeometry[4];  // Advanced Skin's b7: the actor's wetness, the material's flags and its profile
		float skinMaterialFlags[4];
		float skinProfile[28];
		float materialObject[12];           // True PBR's b8
		std::uint32_t cubemapTextures[4];   // t30, t31, t78, t79
		std::uint32_t skinResources[4];     // t71, t74, t72 and the sampler s15
		std::uint32_t materialTextures[4];  // t20, t73, t76, t77
	};
	static_assert(sizeof(LightingFeatureConstants) == 240 && sizeof(LightingFeatureConstants) % 16 == 0, "LightingOrgDraw's layout");
	/** @brief The frame textures those features read: LightingFeatureConstants' cubemapTextures, then its materialTextures. */
	inline constexpr std::array<std::uint32_t, 8> kLightingFeatureRegisters{ 30, 31, 78, 79, 20, 73, 76, 77 };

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
	/** @brief Added to the two above, the depth-only draw of a block-out texture's holes (EFFECT_ORG_HOLES). */
	inline constexpr std::uint32_t kEffectHolesVariant = 4;
	/**
	 * @brief Where such a draw finds its object, in place of vsGeometry's World and PreviousWorld: the frame values the object's own
	 * draws read. Only for a view of the world (DrawsInWorld), whose passes declare those reads.
	 */
	struct EffectObjectRows
	{
		std::uint32_t placements = 0, palettes = 0;  // heap indices (FrameValues::PlacementsIndex, PalettesIndex)
		std::uint32_t slot = 0;
		std::uint32_t paletteRows = 0;                          // 0 for an object without a skin
		std::uint32_t currentPalette = 0, previousPalette = 0;  // their first rows (PaletteRowsOf)
		/** @brief The fog the draw leaves out (Effect.hlsl, EFFECT_ORG_FOG_NO_*). */
		enum Fog : std::uint32_t
		{
			kNoVanilla = 1,  // ISSAOComposite fogs what it drew, while the frame has no composite of the view medium
			kNoMedium = 2,   // that composite covers it, or it is too near the eye for the medium to show
		};
		std::uint32_t fog = 0;
		std::uint32_t pad = 0;
	};
	static_assert(sizeof(EffectObjectRows) == 32, "EffectOrgDraw's ObjectRows and ObjectPalettes");
	/** @brief A TEXCOORD_INDEX draw's indexed texture coordinates (VS b11), latched right after its constants. */
	inline constexpr std::uint32_t kEffectIndexedTexCoordRows = 128;
	inline constexpr std::uint32_t kEffectIndexedTexCoordBytes = kEffectIndexedTexCoordRows * 16;

	/** @brief FrameBuffer (b12) c0-c44 as the draw had it bound, latched with the draw. */
	inline constexpr std::uint32_t kFrameRows = 45;
	inline constexpr std::uint32_t kFrameBytes = kFrameRows * 16;

	/** @brief The engine renders at most four of a scene's shadow lights. */
	inline constexpr std::uint32_t kMaxShadowSlices = 4;

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;              // the RasterProgram (MenuScenesDraws.cpp), never null in a run
		std::array<std::uint8_t, kMaxColours> colours{};  // indices into the view's imports (TargetsOf)
		std::uint32_t colourCount = 0;
		bool intoHdrUi = false;           // its first target is HDR's UI texture, whose alpha says how much of the scene is hidden
		std::uint32_t latchOffset = 0;    // its constants in the run's latch
		std::uint32_t bonesOffset = 0;    // its palettes in the run's latch (a skinned draw's; 0 otherwise, never read)
		std::uint32_t frameOffset = 0;    // its FrameBuffer rows in the run's latch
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
		std::array<std::int32_t, kMaxColours> targets{ -1, -1, -1 };  // the colour targets its draws write, -1 for none
		std::vector<Draw> draws;
		std::vector<std::byte> latch;                                                                // every draw's constants and palettes, written into the client's storage at the run's commit
		Family::Owners owners;                                                                       // the textures' imports and the buffers' leases
		std::optional<std::array<std::uint32_t, kLightingFeatureRegisters.size()>> featureTextures;  // kLightingFeatureRegisters' indices, once a draw asked
		std::uint32_t frameRows = ~0u;                                                               // its inputs' FrameBuffer rows in the latch, ~0u until a draw needs them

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

	/**
	 * @brief The menu scenes (MenuScenesNative.cpp): a menu scene's draws computed by CS from the menu's scene graph, lights and
	 * camera, with DCLF's ports. No engine setup function runs.
	 */
	namespace Native
	{
		/** @brief What a menu render's draws are computed from, read once at the render. */
		struct Inputs
		{
			RE::NiPoint3 eye{};
			RE::NiPoint3 previousEye{};  // a view of the world's, whose draws write motion vectors; zero for the others
			const RE::ShadowSceneNode* sceneNode = nullptr;
			TechniqueInputs technique;
			GeometryPort::PipelineFrame pipeline;
			MaterialPort::MaterialFrame material;
			Snapshot::CameraView camera;
			bool shadowMaps = false;    // the render renders shadow maps (scheme 4 with a depth pass): shadow lights add their descriptor bits
			bool closestPoint = false;  // the colour accumulator sorts by closest point (NiAlphaAccumulator::sortByClosestPoint), which moves the blended groups' bias mode
			// The local map's draws (SampleLocalMapInputs), lit in the engine's own units: the sun as the only light, and the land
			// without its glint and seam bits.
			bool localMap = false;
			// A view of the world (DrawsInWorld): the FrameBuffer (b12) rows its objects' own draws read, which must outlive the call, and
			// their viewport, with no depth bias in its range.
			std::span<const std::byte> frameBlock;
			Family::Viewport viewport;
		};
		Inputs SampleInputs(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, bool a_shadowMaps);
		/** @brief The inputs a scene node and a camera give, with a_hdrOverride the ImageSpace HDR row to light by (null: the current data's). */
		Inputs SampleSceneInputs(const RE::ShadowSceneNode* a_sceneNode, const RE::NiCamera& a_camera, const float* a_hdrOverride,
			GeometryPort::Units a_units = GeometryPort::Units::Scene);

		/**
		 * @brief A root of the local map's culls. A cell's node children (AE 16343) are culled by the frustum (cull mode 3) from their
		 * children down, shown whatever their hidden flag and their stale bound. The other roots take the local map process's own mode,
		 * which keeps every object outside hidden subtrees.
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
			bool fogOfWar = false;              // the fog of war batch runs
			bool water = false;                 // water draws: an exterior that is not a small world (the engine's global AE 391120)
			std::vector<LocalMapRoot> roots;    // the land and objects batch's
		};
		/** @brief The local map's camera and roots, read from the renderer and the loaded cells as its render reads them. */
		LocalMapScene CollectLocalMap(const void* a_renderer);

		/**
		 * @brief The geometry the local map's culls keep, in scene order: under a cell root what is in the frustum (cull mode 3, no
		 * multibounds), elsewhere everything. Hidden objects are left out, a switch node gives its active child, a billboard turns to the
		 * camera.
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
		 * @brief The render's tree detail while it lives: each loaded tree's LOD switch shows child 1 (AE 27097, called with 1).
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
		 * @brief The water port's frame inputs as BSWaterShader sees them in the local map's render (AE 16335): the local map camera's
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
			bool holes = false;  // a block-out texture's holes (AddHoles)
		};

		/**
		 * @brief What an Effect property's draw reads of its geometry (EffectFactsOf). A menu scene reads them where its scene is written,
		 * and the sky's game half copies them into the frame ticket.
		 */
		struct EffectFacts
		{
			std::uint32_t pass = 0, vertex = 0, pixel = 0, rawPixel = 0;  // the pass and shader descriptors
			MaterialPort::MaterialSnapshot material;
			RE::NiColor emittance{ 1.0f, 1.0f, 1.0f };
			float alpha = 1.0f;  // the property's
			RE::NiTransform world, previousWorld;
			std::array<float, 12> projection{};                  // a ProjectedUv pass's MatProj
			ID3D11ShaderResourceView* projectedNoise = nullptr;  // and its noise texture
			RE::NiPoint3 modelCentre{};                          // the model bound's centre
			bool particles = false;                              // a particle system's quads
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
		 * False, with why, for a variant it does not draw.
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
		 * @brief The buffers a TriShape draws, held, so a draw can be made of them without reading its geometry: its renderer data's, or
		 * those of its skin's shown partitions (SkinMesh). Without buffers, or for another kind of geometry, they are null.
		 */
		struct ShapeFacts
		{
			winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
			std::uint64_t vertexDesc = 0;
			std::uint32_t triangles = 0;
			bool triShape = false;  // one the engine draws from its buffers alone, not a dynamic shape
			bool skinMesh = false;  // drawn with its skin's partitions, so only with palettes
		};
		/** @brief Reads a_geometry's buffers, with a_layer a multi-index shape's second index list. A capture point. */
		ShapeFacts ShapeFactsOf(const RE::BSGeometry& a_geometry, bool a_layer = false);
		/**
		 * @brief A skinned geometry's palettes after the engine's per-frame palette update, row by row: the previous frame's, then this
		 * one's (OrgBoneRow). Empty without skin or with more bones than a vertex can name. A capture point.
		 */
		std::vector<float> BoneRows(const RE::BSGeometry& a_geometry);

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
			float radius = 0.0f;                          // the world bound's
			bool emptyOverlay = false;                    // refused as Ineligible::EmptyOverlay: nothing to draw, and nothing missing
			bool hairNormalFlow = false;                  // Hair Specular's flow map
			bool waterReflection = false;                 // the diffuse is the water reflection target
			std::uint32_t extraFeature = 0;               // the permutation's extra feature descriptor: Extended Translucency's material model
			std::optional<std::uint32_t> materialObject;  // a hybrid pass's True PBR material object
			/** @brief What a ProjectedUV pass reads besides: its rows (kExtraRow*, LandBlend's x a kTextureProj*), the frame's part and the four textures. */
			struct Projected
			{
				std::array<float, kExtraRows * 4> rows{};
				std::array<float, 4> globals{};
				Scene::FrameView::ProjectedTextures textures;
				bool diffuseSRGB = false;
			};
			std::optional<Projected> projected;
			// Only read where the scene is written: the local map's land has the sun alone, whose light row is empty.
			Lights lights;
			DrawState state;  // the caller's
		};
		/**
		 * @brief Reads the Lighting facts of a_geometry's own property, or with a_layer of a multi-index shape's layer property, but the
		 * state. False, with why, when it has no pass or its material has no port. A capture point.
		 */
		bool LightingFactsOf(const Inputs& a_in, const RE::BSGeometry& a_geometry, LightingFacts& a_out, std::string& a_why, bool a_layer = false);

		/**
		 * @brief Fills what the material features read of a menu model's draw (LIGHTING_ORG_FEATURES). a_constants are its other
		 * constants, complete. Null, or why the draw cannot be made. Render thread, a capture point.
		 */
		const char* FillLightingFeatures(const RE::BSGeometry& a_geometry, bool a_layer, std::optional<std::uint32_t> a_materialObject, const LightingSceneConstants& a_constants, Run& a_run,
			LightingFeatureConstants& a_out);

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

		/** @brief A local map water draw: the latch rows, the program's descriptor and the states. */
		struct WaterResult
		{
			Water::DrawConstants constants{};
			std::uint32_t vertex = 0;  // the vertex descriptor
			DrawState state;
		};
		/** @brief The engine's water shader object (GetRenderPasses' pass shader). Null before the engine makes it. */
		RE::BSShader* WaterShader();
		/**
		 * @brief The water pass a_facts make in the local map (BSWaterShaderProperty::GetRenderPasses' local map branch, AE 106945),
		 * with BSWaterShader's Setup functions through the water port. False, with why, when it cannot.
		 */
		bool ComputeWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, WaterResult& a_out, std::string& a_why);

		/** @brief One pass of a menu scene in draw order. */
		struct ScenePass
		{
			enum class Kind : std::uint8_t
			{
				Own,       // the geometry's own pass
				Layer,     // a multi-index shape's layer, of its second property
				Holes,     // the depth of the holes a block-out texture cuts into it
				Membrane,  // the membrane pass its Lighting property adds
			};
			RE::BSGeometry* geometry = nullptr;
			Kind kind = Kind::Own;
		};
		/**
		 * @brief A menu root's visible passes in draw order: the batches' in scene order, the opaque decals, the layers, the blended decals
		 * (each of these groups in reverse scene order), the membrane group, the block-out hosts' holes, their membranes and the hosts, then the blended list
		 * sorted far to near.
		 */
		void SceneGeometry(RE::NiAVObject* a_root, const RE::NiCamera& a_camera, bool a_closestPoint, std::vector<ScenePass>& a_out);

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
		 * with its constants (BSUtilityShader::SetupTechnique AE 107759, SetupMaterial AE 107760, SetupGeometry AE 107762). It
		 * reads the geometry, and of a_view neither the viewport nor the FrameBuffer rows. False with an empty a_why when the geometry
		 * has no pass there; false with a_why when CS cannot compute it. A capture point.
		 */
		bool ComputeUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, UtilityResult& a_out, std::string& a_why);

		/** @brief Why a draw was not added to a run: nothing (it was, or it has no pass there), or a kind and its text for the log. */
		class NotDrawn
		{
		public:
			enum class Kind : std::uint8_t
			{
				None,
				Building,     // its program builds on the program service (the next session prebuilds it)
				Streaming,    // a texture is pending, or its full window is not loaded yet
				NoBuffers,    // a geometry with no renderer buffers yet (a head part still loading): the engine draws nothing for it either
				NoPositions,  // a dynamic shape the world pass does not draw yet, such as a head that has just loaded
				Hidden,       // a membrane whose object the world pass does not draw now, so there is nothing for its glow to lie on
				Refused,      // CS cannot draw it
			};

			/** @brief Refused with a_text, a literal, or None for null. */
			constexpr NotDrawn(const char* a_text) :
				kind(a_text ? Kind::Refused : Kind::None), text(a_text) {}
			/** @brief A kind that has one text. */
			constexpr NotDrawn(Kind a_kind, const char* a_text) :
				kind(a_kind), text(a_text) {}

			explicit constexpr operator bool() const { return kind != Kind::None; }
			constexpr const char* Text() const { return text ? text : ""; }

			/** @brief Whether the draw is only left out of this render: a later one can take it. */
			constexpr bool LeftOut() const { return kind != Kind::None && kind != Kind::Refused; }
			/**
			 * @brief Whether the draw can be made later without anything else asking for it: its texture streams in, or its shader or
			 * program is being built. A shader that failed to compile is not waited for.
			 */
			constexpr bool Waits() const { return kind == Kind::Streaming || kind == Kind::Building; }

		private:
			Kind kind;
			const char* text;
		};

		/** @brief a_geometry's name for the log. */
		inline const char* LogName(const RE::BSGeometry& a_geometry) { return a_geometry.name.c_str() ? a_geometry.name.c_str() : "?"; }

		inline constexpr NotDrawn kBuilding{ NotDrawn::Kind::Building, "its program is still building" };
		inline constexpr NotDrawn kStreaming{ NotDrawn::Kind::Streaming, "a texture it samples is still streaming in" };
		inline constexpr NotDrawn kNoBuffers{ NotDrawn::Kind::NoBuffers, "no renderer buffers" };
		inline constexpr NotDrawn kNoPositions{ NotDrawn::Kind::NoPositions, "the scene has no positions of its dynamic shape yet" };
		inline constexpr NotDrawn kHidden{ NotDrawn::Kind::Hidden, "the scene does not draw its object now" };

		/**
		 * @brief Appends a_geometry's Utility draw in a_view to a_run (none when it has no pass there).
		 */
		NotDrawn AddUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, Run& a_run, std::string& a_detail);
		/** @brief AddUtility from a copy: a_result, which ComputeUtility gave for a view of the same camera, and its shape. Reads no geometry. */
		NotDrawn AddUtility(const UtilityView& a_view, const UtilityResult& a_result, const ShapeFacts& a_shape, Run& a_run, std::string& a_detail);
		/** @brief Appends a land draw of the local map from its copied facts. */
		NotDrawn AddLand(const Inputs& a_in, const LightingFacts& a_facts, const ShapeFacts& a_shape, Run& a_run, std::string& a_detail);
		/** @brief Appends a water draw of the local map (ComputeWater) from its copied facts, with the local map camera's FrameBuffer rows. */
		NotDrawn AddWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, const ShapeFacts& a_shape, const UtilityView& a_view, Run& a_run,
			std::string& a_detail);
		/**
		 * @brief Logs why a draw was not added: once per reason, or, when it is only left out of this render (NotDrawn::LeftOut), the
		 * scene's first such draw. a_scene names the scene, a literal, and a_batch the draw's batch. Render owner.
		 */
		void Refuse(const char* a_scene, std::string_view a_batch, const char* a_name, NotDrawn a_why, const std::string& a_detail);

		/** @brief FrameBuffer rows for a camera: SetCameraData's camera rows, no previous camera, the frame's ratios. */
		void UtilityFrameRows(const ShadowCameras::Camera& a_matrices, float (*a_out)[4]);

		/**
		 * @brief A loading model's shadow lights, depth pass and shadow masks for a render of scheme 4 with its depth pass, in
		 * UI3DSceneManager::Render's order (MenuScenesShadows.cpp): the menu light loop (AE 52729) by CS's ports (camera update, keep, mask
		 * index, scissor, Accumulate's bookkeeping, Render's targets, slices and light transforms) with each map drawn from the menu
		 * geometry, then the depth pass of a_passes (the colour pass's SceneGeometry) into kMAIN's depth, then the menu masks. A draw CS
		 * cannot compute is left out and logged.
		 */
		void RenderShadowsAndDepth(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, RE::NiAVObject* a_root, const Inputs& a_in,
			std::span<const ScenePass> a_passes);
		/** @brief The menu light loop's camera updates alone, for a render without a depth pass: they set the shadow lights' lodDimmer. */
		void DimShadowLights(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera);

		/**
		 * @brief LocalMapRenderer::Render (AE 16335) by CS: the land and objects, their water and the fog of war computed from the
		 * scene (CollectLocalMap, LocalMapVisible) into kLOCAL_MAP_SWAP, then ISLocalMap staged into kLOCAL_MAP. No engine render function
		 * runs. It has two halves (MenuScenesLocalMapRender.cpp): the first copies all it reads of the engine, the second draws the copy.
		 * This runs both at once, for the map menu, whose render the UI stage calls where the scene can be read. Render owner.
		 */
		void RenderLocalMap(const void* a_renderer);
		/**
		 * @brief LocalMapRenderer::Render for another plugin: the first half now, on the game thread. The copy goes to the
		 * render thread in the next frame ticket (TicketPart::LocalMap) and is drawn once, at the start of a UI stage. Of several asked
		 * for before that, the newest is drawn.
		 */
		void RequestLocalMap(const void* a_renderer);
		/** @brief At install: the ticket part of RequestLocalMap and its draw at the UI stage's start. */
		void RegisterLocalMapRequests();

		/** @brief The plugins' maps since the start. */
		struct LocalMapCounts
		{
			std::uint64_t asked = 0, drawn = 0;
		};
		/** @brief Any thread. */
		LocalMapCounts PluginLocalMapCounts();
		/** @brief Render thread, at setup: queues the programs the local map's draws take, so its first render draws them all. */
		void QueueLocalMapPrograms();

		// Shared by the menu scenes' draws (MenuScenesNative.cpp) and the world membranes (MenuScenesMembranes.cpp).
		/**
		 * @brief What a membrane pass reads of its geometry (FactsOf). A menu scene's draws read the geometry too, where its scene is
		 * written. For the world and first person the game half copies the facts (MembraneCopy), and the draw reads only the copy.
		 */
		struct MembraneFacts
		{
			const RE::BSGeometry* geometry = nullptr;
			const RE::BSEffectShaderData* data = nullptr;  // a Lighting property's, null for any other
			RE::NiBound bound;                             // the world bound
			std::uint64_t flags = 0;                       // the Lighting property's
			bool material = false;                         // it has a material
			float materialAlpha = 1.0f;                    // the material's
			std::optional<RE::NiBound> fadeBound;          // the fade node's world bound, none without one
			const RE::NiTexture* normalTexture = nullptr;  // the material's
			const RE::NiTexture* diffuseTexture = nullptr;
			std::array<float, 4> textureTransform{ 0.0f, 0.0f, 1.0f, 1.0f };  // the material's texture offset and scale
			bool alpha = false;                                               // an alpha property
			std::uint16_t alphaFlags = 0;
			std::uint8_t alphaThreshold = 0;
			// A copy only:
			const ShapeFacts* shape = nullptr;       // its buffers
			std::optional<EffectObjectRows> object;  // the scene object the pass covers, whose placement and palettes the vertex stage reads
			// The world pass's positions of a dynamic shape, which its vertex buffer does not hold. Its glow must lie on what that pass drew.
			std::uint32_t positionsAt = ~0u;  // where the run's latch holds them, ~0u for none
			bool AlphaTesting() const { return alpha && (alphaFlags & (1u << 9)); }
		};

		/**
		 * @brief Whether a_object is a fade node whose fadeAmount is 0 (Actor::SetAlpha, a fade out that ended). BSFadeNode::OnVisible
		 * (SE 98848, AE 105485) doesn't go on to its children then, so nothing under it is drawn, a membrane included. Fade type 6
		 * doesn't ask for the amount.
		 */
		bool FadedAway(const RE::NiAVObject& a_object);

		/** @brief a_geometry's membrane facts, read now. */
		MembraneFacts FactsOf(const RE::BSGeometry& a_geometry);

		/**
		 * @brief The membrane pass descriptor BSLightingShaderProperty::GetRenderPasses (AE 106516) adds for a Lighting property with
		 * effect data (an enchantment glow), or 0 when it adds none. It adds no pass at all with alpha 0. Any other alpha or fade leaves the
		 * membrane as it is: its colour comes from the effect data alone (AE 107529).
		 */
		std::uint32_t MembranePassOf(const MembraneFacts& a_facts);

		/** @brief Whether a_facts' membrane has a block-out texture, which cuts holes into its host. */
		bool CutsHoles(const MembraneFacts& a_facts);

		/**
		 * @brief A Lighting property's membrane pass, in the membrane group (accumulation hint 3), whatever its fade node's
		 * fade (0 for a menu model).
		 */
		NotDrawn AddMembrane(const Inputs& a_in, const MembraneFacts& a_facts, Run& a_run, std::string& a_detail);

		/**
		 * @brief The holes a membrane's block-out texture cuts into its host, as the Utility pass GetRenderPasses adds for them (accumulation
		 * hint 14, technique 0x102082): depth only, a little nearer than the host, wherever the texture's green reaches the data's
		 * reference. What is drawn into the holes afterwards is the membrane, which takes the same bias. The host fails its depth test there.
		 */
		NotDrawn AddHoles(const Inputs& a_in, const MembraneFacts& a_facts, Run& a_run, std::string& a_detail);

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
		Family::Client<Run, View>& Clients();
		// One per shader.
		Family::EngineDrawPrograms& UtilityPrograms();
		Family::EngineDrawPrograms& LightingPrograms();
		Family::EngineDrawPrograms& EffectPrograms();
		Family::EngineDrawPrograms& WaterPrograms();
		/** @brief The format of a_view's import a_index, or 0 without one. */
		std::uint32_t ColourFormat(View a_view, std::uint32_t a_index);
		std::uint32_t DepthFormat(View a_view);
		/**
		 * @brief Hands a run to its view's client, or keeps its imports alive when the client cannot take it now. True
		 * when submitted.
		 */
		bool Hand(std::shared_ptr<Run> a_run);
		/** @brief Hand for a run with draws. One without only keeps its imports alive. */
		void HandDraws(std::shared_ptr<Run> a_run);

		/** @brief Graph build: the pass of the first-person colour epoch that draws the staged run. Null without the view's resources. */
		std::shared_ptr<org::RenderPass> MakeFirstPersonPass(const Api::PassContext& a_context);
		/**
		 * @brief Render thread, before the first-person colour epoch is submitted: a_run is what its commit takes, null for no draws.
		 * a_owners hold what it reads.
		 */
		void StageFirstPerson(std::shared_ptr<Run> a_run, std::vector<std::shared_ptr<const void>>& a_owners);
		/** @brief Inside the first-person colour epoch's commit: writes the staged run's latch and opens its draws, or draws nothing without one. */
		void CommitFirstPerson(const Api::ViewPointContext& a_context);
	}
}
