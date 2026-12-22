#pragma once

#include "RenderGraph/BufferRef.h"

// Precipitation, in graph mode: the render graph draws the rain and snow (BSParticleShader's ENVCUBE techniques) with CS's Particle.hlsl.
// A shader effect's particle shader geometry (the Particle techniques) is a DCLF scene object (Features/ParticleShader).
// The game half takes the precipitation geometry into the frame ticket, and the render half computes each pass's constants and draws
// them through the family's client after the forward epoch (PrecipitationNative.cpp).

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace DCLF::Features::Precipitation
{
	/** @brief Whether a particle technique is EnvCubeSnow or EnvCubeRain. */
	inline constexpr bool PrecipitationTechnique(std::uint32_t a_descriptor) { return a_descriptor == 4 || a_descriptor == 5; }
	/** @brief EnvCubeRain. */
	inline constexpr std::uint32_t kRainTechnique = 5;

	/**
	 * @brief The engine targets a draw may name. The rain writes its normal into the temporal mask for the water's temporal blend.
	 */
	inline constexpr std::array<std::int32_t, 6> kTargets{ 1, 4, 5, 7, 85, 86 };
	inline constexpr std::uint32_t kMaxColours = 2;

	/** @brief The material slots a draw samples: source, grayscale, occlusion map, underwater mask. */
	inline constexpr std::uint32_t kMaterialSlots = 4;
	/** @brief Whether a draw samples slot a_slot. The ENVCUBE techniques read all but the grayscale (t1). */
	constexpr bool SlotRead(std::uint32_t a_slot) { return a_slot != 1; }

	/** @brief The rows of each of Particle.hlsl's constant groups: VS b0 (ScaleAdjust), VS b2 (ENVCUBE's 23), PS b2 (2). */
	inline constexpr std::uint32_t kVSTechniqueRows = 1, kVSGeometryRows = 23, kPSGeometryRows = 2;

	/** @brief ParticleOrgRain in Particle.hlsl: Real Rain's values of a rain draw, zero for snow. */
	struct RainConstants
	{
		float4 textureBounds, dropVelocity, gustPush, cameraVelocity;
		float2 textureRadiusScale;
		float projectionScale[2];
		float renderSize[2];
		float fallPhase, motionStretch;
		float rainVisibility, rainRate, storminess;
		std::uint32_t enable;
		std::uint32_t copyIndexCount;   // the volume's index count; the draw repeats it once per copy
		std::uint32_t raindropNormals;  // the raindrop texture's heap index
		float eyeHeight;                // the drawn camera's world height
		std::uint32_t padding;
	};
	static_assert(sizeof(RainConstants) == 128, "ParticleOrgRain's layout");

	/** @brief ParticleOrgDraw in Particle.hlsl, 736 bytes. */
	struct DrawConstants
	{
		float vsTechnique[kVSTechniqueRows][4];
		float vsGeometry[kVSGeometryRows][4];
		float psGeometry[kPSGeometryRows][4];
		std::uint32_t descriptors[4];  // CS's permutation block: vertex, pixel, extra, extra feature
		float effectRadius;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t padding0;
		std::uint32_t textures[kMaterialSlots];
		std::uint32_t samplers[kMaterialSlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];  // the draw's VertexDesc
		std::uint32_t padding[2];
		Integrations::PhysicalSky::OrgHandles physSky;  // the same for every draw of a run
		RainConstants rain;
	};
	static_assert(sizeof(DrawConstants) == 736, "ParticleOrgDraw's layout");

	/** @brief One draw's latch region: values, strict lights, then the directional shadow record, as the water's. */
	struct DrawLatch
	{
		DrawConstants constants;
		std::byte strictLights[Water::kStrictLightBytes];
		std::byte directionalShadow[Water::kDirectionalShadowBytes];
	};
	static_assert(sizeof(DrawLatch) % 16 == 0, "a draw's latch region keeps 16-byte rows");

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;  // the RasterProgram
		std::array<std::uint8_t, kMaxColours> colours{};  // indices into kTargets
		std::uint32_t colourCount = 0;
		std::uint32_t stencilRef = 0;
		std::uint32_t indexCount = 0;
		Family::Viewport viewport;
		DrawLatch latch{};
	};

	/** @brief A draw's run. Particle.hlsl's push block uses the water's header layout. */
	struct Run
	{
		std::vector<Draw> draws;
		std::array<std::uint32_t, Water::kHeaderRegisters.size()> headerIndices{};
		Family::Owners owners;
	};

	/** @brief Resolves a run's headers into a_run. False, reported, when one cannot be read. Render thread. */
	bool ResolveRunHeaders(Run& a_run);

	Api::Feature Feature();

	/** @brief At install: has the family's client made once the render graph is up. */
	void InstallSetup();

	/** @brief Registers the game half's capture of the rain and snow geometry (TicketPart::Precipitation). At install. */
	void RegisterNativeCapture();

	/**
	 * @brief Render owner, at the main pass's blended draw point after the forward epoch, where the engine's grouped alphas
	 * draw the rain and snow: draws the frame ticket's precipitation through the client as BSParticleShader's ENVCUBE passes.
	 */
	void NativePrecipitation();

	namespace PrecipitationDraws
	{
		/** @brief Makes the client and queues its programs. Main thread, at CS's setup. */
		void Setup();
		/** @brief Whether a draw is taken now. A tap error when not. */
		bool CanTake();
		/** @brief How the client reads the published id a bound header or slot exports. */
		Family::InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, or null. a_building is set true when null means it is still building on the program service. */
		std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building);
		/** @brief Keeps a refused draw's imports and leases as long as a run's. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs the anchor with a_run's draws. False means they were not drawn, and that is logged. */
		bool Submit(std::shared_ptr<Run> a_run);
		std::string Status();
	}
}
