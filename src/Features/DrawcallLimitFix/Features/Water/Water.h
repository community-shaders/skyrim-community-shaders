#pragma once

#include <atomic>

#include "RenderGraph/BufferRef.h"

// The render graph draws the main camera's water and its mask (the Stencil technique). The scene path claims plain water, drawn from the
// ranges the colour epoch culled (Draw/WaterRanges.cpp). The wading displacement mesh and what the scene path refuses are computed at the
// driver's water points (WaterBatches.cpp, WaterNative.cpp) and drawn by WaterDraws.cpp. The displacement simulation stays the engine's.

#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "SceneRenderer/EngineAccess/Family/LitHeaders.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace SceneRenderer::Direct::detail
{
	struct SiteRun;
}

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

	using Kind = GpuTextures::ViewKind;

	inline constexpr std::uint32_t kMaterialSlots = 12;

	/** @brief The material slots' declared dimension: the cubemap at t3, 2D textures elsewhere. */
	constexpr Kind MaterialKind(std::uint32_t a_slot) { return a_slot == 3 ? Kind::Cube : Kind::Texture2D; }

	/** @brief Slots a view does not sample are latched as null views, whatever the engine left bound. */
	constexpr bool SlotRead(View a_view, std::uint32_t a_slot) { return a_view == View::Surface && a_slot != 0; }

	constexpr bool HeadersRead(View a_view) { return a_view == View::Surface; }

	/** @brief The rows of each engine constant group the latch takes (Water.hlsl's packoffsets). */
	inline constexpr std::array<std::uint32_t, 6> kGroupRows{ 1, 6, 14, 5, 14, 22 };  // VS b0, b1, b2, PS b0, b1, b2

	/** @brief WaterOrgDraw in Water.hlsl, 1232 bytes. */
	struct DrawConstants
	{
		float vsTechnique[1][4];
		float vsMaterial[6][4];
		float vsGeometry[14][4];
		float psTechnique[5][4];
		float psMaterial[14][4];
		float psGeometry[22][4];
		std::uint32_t descriptors[4];  // CS's permutation block: vertex, pixel, extra, extra feature
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t vertexLayout[2];
		std::uint32_t textures[kMaterialSlots];
		std::uint32_t samplers[kMaterialSlots];
		RenderGraph::BufferRef vertexRef;                   // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;                    // the index buffer's
		Integrations::PhysicalSky::LatchedHandles physSky;  // the run's, the same for every draw
	};
	static_assert(sizeof(DrawConstants) == 1232, "WaterOrgDraw's layout");

	using DrawLatch = Family::LitHeaders::DrawLatch<DrawConstants>;
	static_assert(sizeof(DrawLatch) == 1616);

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

	/** @brief What a view's client is made for. Targets and published inputs are fixed per view, so neither is part of it. */
	struct Shape
	{
		View view = View::Surface;
		bool operator==(const Shape&) const = default;
	};

	/** @brief The batch's water that DCLF claims: the colour commit's draws of the deferred range, for target set variant. Drawn before the others. */
	struct ClaimedWater
	{
		Direct::detail::SiteRun* cpuRun = nullptr;        // a CPU-driven frame's (Draws::TakeCpuRange)
		std::shared_ptr<const Draws::GpuRange> gpuRange;  // a GPU-driven frame's, while the stage draws the water (Draws::TakeGpuRange)
		std::uint32_t variant = 0;
		explicit operator bool() const { return cpuRun || gpuRange; }
	};

	struct Run
	{
		View view = View::Surface;
		std::vector<Draw> draws;
		Family::LitHeaders::Indices headerIndices{};
		Integrations::PhysicalSky::LatchedHandles physSky{};  // Physical Sky's resources and samplers, latched with every draw
		Family::Owners owners;                                // the textures' imports and the buffers' leases
		// Its owners are in owners.
		ClaimedWater claimed;
		// Set by the first commit that hands claimed on, because it belongs to that frame and a later commit of the same run must not repeat it.
		mutable std::atomic<bool> claimedHanded{ false };
	};

	Api::Feature Feature();

	/** @brief The main camera's mask batch in the driver's RenderWorld. Render owner. */
	void NativeMaskBatch();

	/** @brief The main camera's surface batch in the driver's RenderWorld, the wading surface first. Render owner. */
	void NativeSurfaceBatch();

	namespace WaterDraws
	{
		/** @brief Makes both views' clients and queues their programs. Main thread, at CS's setup. */
		void Setup();
		Family::Client<Run, View>& Clients();
		Family::EngineDrawPrograms& Programs();
	}
}
