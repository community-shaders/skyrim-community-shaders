#pragma once

#include <atomic>

#include "RenderGraph/BufferRef.h"

// Water, in graph mode: the render graph draws the main camera's water, its mask (Stencil technique) and the water itself. Details are
// in docs/development/engine/water.md.
// DCLF's scene path draws the water it claims in its water epochs. The rest (the wading displacement mesh, and water the scene path
// refuses) is computed at the driver's water points from the tracked water shapes and the water port's constants (WaterBatches.cpp,
// WaterNative.cpp), and an ORG pass at the EngineDraws anchor draws it with CS's Water.hlsl (WaterDraws.cpp).
// The water displacement simulation stays the engine's.

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace SceneRenderer::Draws
{
	struct GpuRange;
}

namespace DCLF::Features::Water
{
	enum class View : std::uint8_t
	{
		Mask,     // the Stencil technique: the water's normal mask (kNORMAL_TAAMASK_SSRMASK or its swap) and motion vectors
		Surface,  // the water techniques: kMAIN, or kRAW_WATER when ISWaterBlend composites the water after
		Count
	};

	/** @brief The engine targets a view's draws may name. A draw naming any other is not drawn. */
	inline constexpr std::array<std::int32_t, 3> kMaskTargets{ 4, 5, 7 };       // kNORMAL_TAAMASK_SSRMASK, its swap, kMOTION_VECTOR
	inline constexpr std::array<std::int32_t, 3> kSurfaceTargets{ 1, 88, -1 };  // kMAIN, kRAW_WATER

	/** @brief How many colour targets a view's pixel stage writes. */
	inline constexpr std::uint32_t TargetsOf(View a_view) { return a_view == View::Mask ? 2u : 1u; }

	/**
	 * @brief The header registers Water.hlsl's pixel stage reads by handle, in its EXTERN order (WATER_ORG_RESOURCES).
	 * The directional shadow record (t98) is a latch region instead, between 77 and 102 in the push block.
	 */
	inline constexpr std::array<std::uint32_t, 18> kHeaderRegisters{ 17, 18, 19, 22, 25, 26, 30, 31, 35, 36, 37, 50, 60, 70, 76, 77, 102, 103 };

	using Kind = GpuTextures::ViewKind;

	/** @brief Each header register's declared dimension. A buffer is read only when published. */
	inline constexpr std::array<Kind, 18> kHeaderKinds{
		Kind::Texture2D,       // t17 DepthTexture
		Kind::Texture2D,       // t18 SharedShadowMap
		Kind::Texture3D,       // t19 the fog's near volume
		Kind::Texture3D,       // t22 the fog's far volume
		Kind::Cube,            // t25 CloudShadowsTexture
		Kind::Cube,            // t26 CloudSelfShadowTexture
		Kind::Cube,            // t30 EnvReflectionsTexture
		Kind::Cube,            // t31 EnvTexture
		Kind::Buffer,          // t35 lights
		Kind::Buffer,          // t36 lightList
		Kind::Buffer,          // t37 lightGrid
		Kind::Texture3D,       // t50 SkylightingProbeArray
		Kind::Texture2D,       // t60 ShadowHeightTexture
		Kind::Texture2D,       // t70 TexPrecipOcclusion
		Kind::Texture2D,       // t76 EnvIBLTexture
		Kind::Texture2D,       // t77 SkyIBLTexture
		Kind::Buffer,          // t102 LocalShadows
		Kind::Texture2DArray,  // t103 LocalShadowMaps
	};

	inline constexpr std::uint32_t kMaterialSlots = 12;

	/** @brief The material slots' declared dimension: the cubemap at t3, 2D textures elsewhere. */
	constexpr Kind MaterialKind(std::uint32_t a_slot) { return a_slot == 3 ? Kind::Cube : Kind::Texture2D; }

	/**
	 * @brief Whether a_view's pixel stage samples material slot a_slot. The mask samples none and the surface never samples t0.
	 * Slots not sampled are latched as null views, whatever the engine left bound.
	 */
	constexpr bool SlotRead(View a_view, std::uint32_t a_slot) { return a_view == View::Surface && a_slot != 0; }

	/** @brief Whether a_view's pixel stage reads the headers. The mask reads none. */
	constexpr bool HeadersRead(View a_view) { return a_view == View::Surface; }

	/** @brief The headers before the directional shadow record in the push block. */
	inline constexpr std::size_t kHeadersBeforeShadow = 16;
	/** @brief Deferred's directional shadow record (ShadowSampling.hlsli), written by the CPU and copied into each draw's latch. */
	inline constexpr std::uint32_t kDirectionalShadowRegister = 98;

	/** @brief The rows of each engine constant group the latch takes (Water.hlsl's packoffsets). */
	inline constexpr std::array<std::uint32_t, 6> kGroupRows{ 1, 6, 14, 5, 14, 22 };  // VS b0, b1, b2, PS b0, b1, b2

	/** @brief WaterOrgDraw in Water.hlsl, 1152 bytes. */
	struct DrawConstants
	{
		float vsTechnique[1][4];
		float vsMaterial[6][4];
		float vsGeometry[14][4];
		float psTechnique[5][4];
		float psMaterial[14][4];
		float psGeometry[22][4];
		std::uint32_t descriptors[4];  // CS's permutation block: vertex, pixel, extra, extra feature
		float effectRadius;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t padding;
		std::uint32_t textures[kMaterialSlots];
		std::uint32_t samplers[kMaterialSlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];
		std::uint32_t padding2[2];
		Integrations::PhysicalSky::OrgHandles physSky;  // the run's, the same for every draw
	};
	static_assert(sizeof(DrawConstants) == 1248, "WaterOrgDraw's layout");

	/** @brief Light Limit Fix's PS b3 (StrictLightDataValues), 1232 bytes. */
	inline constexpr std::size_t kStrictLightBytes = 1232;

	/** @brief DirectionalShadowLightData (t98), 352 bytes. */
	inline constexpr std::size_t kDirectionalShadowBytes = 352;

	/** @brief One draw's latch region: its values, its strict lights, then the directional shadow record. */
	struct DrawLatch
	{
		DrawConstants constants;
		std::byte strictLights[kStrictLightBytes];
		std::byte directionalShadow[kDirectionalShadowBytes];
	};
	static_assert(sizeof(DrawLatch) == 2832 && sizeof(DrawLatch) % 16 == 0, "a draw's latch region keeps 16-byte rows");

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;    // the RasterProgram (WaterDraws.cpp)
		std::array<std::uint8_t, 2> colours{};  // indices into the view's targets (kMaskTargets, kSurfaceTargets)
		std::uint32_t stencilRef = 0;
		std::uint32_t indexCount = 0;
		Family::Viewport viewport;
		DrawLatch latch{};
	};

	/**
	 * @brief What a view's client is made for. Targets and published inputs are fixed per view, so neither is part of it.
	 * Headers and slots are read by heap index, resolved per batch.
	 */
	struct Shape
	{
		View view = View::Surface;
		bool operator==(const Shape&) const = default;
	};

	/**
	 * @brief A batch's water that DCLF claims: the colour commit's draws of the batch's deferred range, which the anchor's pass draws
	 * into target set variant, before the batch's draws it computes. Empty for none.
	 */
	struct ClaimedWater
	{
		void* cpuRun = nullptr;                           // a CPU-driven frame's (Draws::TakeCpuRange)
		std::shared_ptr<const Draws::GpuRange> gpuRange;  // a GPU-driven frame's, while the stage draws the water (Draws::TakeGpuRange)
		std::uint32_t variant = 0;
		explicit operator bool() const { return cpuRun || gpuRange; }
	};

	/** @brief A batch's draws, as the anchor's pass records them. */
	struct Run
	{
		View view = View::Surface;
		std::vector<Draw> draws;
		std::array<std::uint32_t, kHeaderRegisters.size()> headerIndices{};  // every header's heap index (an import, a published id's, a null view)
		Integrations::PhysicalSky::OrgHandles physSky{};                     // Physical Sky's resources and samplers, latched with every draw
		Family::Owners owners;                                               // the textures' imports and the buffers' leases
		// DCLF's water of the batch. Its owners are in owners.
		ClaimedWater claimed;
		// Set by the first commit that hands claimed on. It belongs to that frame, so a later commit of the same run (no new batch)
		// must not hand it on again.
		mutable std::atomic<bool> claimedHanded{ false };
	};

	Api::Feature Feature();

	/** @brief The driver's RenderWorld: the main camera's water mask batch. Render owner. */
	void NativeMaskBatch();

	/** @brief The driver's RenderWorld: the main camera's water surface batch. Render owner. */
	void NativeSurfaceBatch(RE::BSShaderAccumulator* a_accumulator);

	namespace WaterDraws
	{
		/** @brief Makes both views' clients and queues their programs. Main thread, at CS's setup. */
		void Setup();
		/** @brief Whether a_view's batch is taken now. A tap error when not. */
		bool CanTake(View a_view);
		/** @brief Whether a frame revision registered a_view's client, so the stages that hold it can draw DCLF's water. */
		bool Registered(View a_view);
		/** @brief How a_view's client reads the published id a bound header or slot exports. */
		Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, or null. a_building is set true when null means it is still building on the program service. */
		std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building);
		/** @brief Changes when a program Program returned may be replaced (Family::EngineDrawPrograms::Epoch), so a kept one is dropped. */
		std::uint64_t ProgramEpoch();
		/** @brief Keeps a batch's imports and leases alive when it ran nothing, so the next batches find them. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs a_run's view at the anchor. False means its draws were not drawn, and that is logged. */
		bool Submit(std::shared_ptr<Run> a_run);
		std::string Status();
	}
}
