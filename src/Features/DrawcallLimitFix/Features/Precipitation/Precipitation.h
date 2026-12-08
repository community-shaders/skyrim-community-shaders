#pragma once

#include "RenderGraph/BufferRef.h"

// Precipitation, in graph mode: the render graph draws the engine's BSParticleShader draws in the engine's place. Those are the
// rain and snow (the ENVCUBE techniques, through DrawTriShape) and the effect particles (the Particle techniques, through
// DrawParticleShaderTriShape): the glow of a shader effect on an actor, such as Detect Life's or a fire hit's, is its
// ShaderReferenceEffect's particle shader geometry.
// They draw through the grouped alphas (AE 107673 +0x1F3), mixed with every other blended draw, so there is no batch to hook.
// Each draw is latched at its draw function and drawn at once as its own run at the EngineDraws anchor, with CS's Particle.hlsl.
// A draw the family cannot take is drawn by the engine, logged once per reason, with nobody vouching for it.

#include "Features/DrawcallLimitFix/Api/Feature.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawFamily.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawProgram.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"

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
	/** @brief Whether a particle technique is one of the Particle techniques (plain, grayscale to colour, to alpha, or both). */
	inline constexpr bool EffectParticleTechnique(std::uint32_t a_descriptor) { return a_descriptor <= 3; }
	/** @brief Whether a particle technique reads the grayscale (t1). */
	inline constexpr bool GrayscaleTechnique(std::uint32_t a_descriptor) { return a_descriptor >= 1 && a_descriptor <= 3; }
	/** @brief EnvCubeRain: the technique Rain Refraction draws its refractive rain with. */
	inline constexpr std::uint32_t kRainTechnique = 5;

	/**
	 * @brief The engine targets a draw may name. The water drawn earlier leaves its temporal mask bound, and the rain writes its
	 * normal there for the water's temporal blend. A draw naming another second target draws into kMAIN alone.
	 */
	inline constexpr std::array<std::int32_t, 6> kTargets{ 1, 4, 5, 7, 85, 86 };
	inline constexpr std::uint32_t kMaxColours = 2;

	/** @brief The material slots a draw samples: source, grayscale, occlusion map, underwater mask. */
	inline constexpr std::uint32_t kMaterialSlots = 4;
	/**
	 * @brief Whether a draw of technique a_descriptor samples slot a_slot. The ENVCUBE techniques read all but the grayscale (t1);
	 * the Particle techniques read the source (t0) and, with a grayscale, t1.
	 */
	constexpr bool SlotRead(std::uint32_t a_descriptor, std::uint32_t a_slot)
	{
		if (PrecipitationTechnique(a_descriptor))
			return a_slot != 1;
		return a_slot == 0 || (a_slot == 1 && GrayscaleTechnique(a_descriptor));
	}

	/**
	 * @brief DrawParticleShaderTriShape's vertex (SE 75490, AE 77277): the CPU vertices it copies into the dynamic ring, laid out
	 * as its input layout: POSITION R32G32B32A32_FLOAT, NORMAL R32G32B32A32_FLOAT, TEXCOORD0 R32G32B32_FLOAT, TEXCOORD1
	 * R8G8B8A8_SINT. It draws them as quads with the renderer's quad index list.
	 */
	inline constexpr std::uint32_t kEffectParticleStride = 0x30;

	/** @brief Rain Refraction's raindrop normals (Particle.hlsl's t80), which CS binds for refractive rain. */
	inline constexpr std::uint32_t kRaindropRegister = 80;

	/**
	 * @brief The draws a frame's stage run holds to begin with (CS_DCLF_PRECIPITATION_DRAWS): the rain or snow, and an effect particles
	 * draw per shader effect on screen. A frame with more raises the client's capacity for the next revision (PrecipitationDraws.cpp).
	 */
	inline constexpr std::uint32_t kInitialRunDraws = 32;
	/** @brief The most a frame's stage run holds. Each draw's latch is about 2.2 KB a run, so the capacity stops here. */
	inline constexpr std::uint32_t kMaxRunDraws = 16 * kInitialRunDraws;

	/** @brief The rows of each engine constant group the latch takes: VS b0 (ScaleAdjust), VS b2 (ENVCUBE's 23), PS b2 (2). */
	inline constexpr std::uint32_t kVSTechniqueRows = 1, kVSGeometryRows = 23, kPSGeometryRows = 2;

	/** @brief ParticleOrgDraw in Particle.hlsl, 592 bytes. */
	struct DrawConstants
	{
		float vsTechnique[kVSTechniqueRows][4];
		float vsGeometry[kVSGeometryRows][4];
		float psGeometry[kPSGeometryRows][4];
		float projection[4];         // FrameBuffer: CameraProj[0][0], CameraProj[1][1], DynamicResolutionParams1.xy
		float bufferDim[4];          // SharedData::BufferDim
		float rainRefraction[3][4];  // FeatureData: RainRefractionSettings
		std::uint32_t descriptors[4];  // CS's permutation block: vertex, pixel, extra, extra feature
		float effectRadius;
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t raindropNormals;  // t80's heap index
		std::uint32_t textures[kMaterialSlots];
		std::uint32_t samplers[kMaterialSlots];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];  // an ENVCUBE draw's VertexDesc; unread for the Particle techniques' fixed layout
		std::uint32_t padding[2];
	};
	static_assert(sizeof(DrawConstants) == 592, "ParticleOrgDraw's layout");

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
		// Shared, so a commit's merge of the frame's earlier draws copies no latches. Written only before the draw is submitted.
		std::shared_ptr<DrawLatch> latch = std::make_shared<DrawLatch>();
	};

	/** @brief A draw's run. Particle.hlsl's push block uses the water's header layout. */
	struct Run
	{
		std::vector<Draw> draws;
		std::array<std::uint32_t, Water::kHeaderRegisters.size()> headerIndices{};
		std::uint64_t revision = 0;
		Family::Owners owners;

		/** @brief What the recording depends on: everything but the latched values and counts (PrecipitationDraws.cpp). */
		std::uint64_t Hash() const;
	};

	/**
	 * @brief The grouped alphas' state for an effect particles pass that the alpha property does not give, as guest's engine state
	 * shows it (CS_DCLF_EFFECT_PARTICLES_OBSERVE): write mode 1, cull mode 1, depth bias 0. Native reads these; guest takes the engine's.
	 */
	inline constexpr std::uint32_t kEffectParticleWriteMode = 1, kEffectParticleCull = 1, kEffectParticleDepthBias = 0;
	/** @brief SetupGeometry's sampler modes (address, filter) for t0 (the texture) and t1 (the palette). */
	inline constexpr std::array<std::array<std::uint32_t, 2>, kMaterialSlots> kEffectParticleSamplers{ { { 0, 2 }, { 0, 1 }, { 0, 0 }, { 0, 0 } } };
	/** @brief The BSParticleShaderProperty bytes an effect particles draw's constants read: +0x30 (alpha) to the end, +0x190. */
	inline constexpr std::size_t kEffectParticlePropertyStart = 0x30, kEffectParticlePropertyEnd = 0x190;

	/** @brief An effect's particle shader geometry as the game half takes it: what BSParticleShader's setup and draw read. */
	struct EffectParticle
	{
		std::vector<std::byte> vertices;  // the quads, kEffectParticleStride bytes a vertex
		std::array<std::byte, kEffectParticlePropertyEnd - kEffectParticlePropertyStart> property{};
		RE::NiTransform world;
		float radius = 0.0f;  // the world bound's, CS's EffectRadius
		std::uint32_t technique = 0;  // 0-3: the greyscale colour (1) and alpha (2) bits
		std::uint32_t depthMode = 0;
		std::uint16_t alphaFlags = 0;
		bool blending = false;
		bool sourceAlphaBlend = false;  // Linear Lighting's SourceAlphaBlend for the pass
		// Held: the draw is built after the game half took it, and the effect can release its textures by then.
		winrt::com_ptr<ID3D11ShaderResourceView> textureView;  // t0
		winrt::com_ptr<ID3D11ShaderResourceView> paletteView;  // t1
	};

	/** @brief Takes a_geometry's draw now (engine reads). False when it draws nothing. */
	bool TakeEffectParticle(const RE::BSGeometry& a_geometry, EffectParticle& a_out);

	/**
	 * @brief SetupTechnique's VS b0 and SetupGeometry's VS b2 and PS b2 for a_particle, with the frame's ScaleAdjust (x, y), VParams,
	 * position adjustment and view-projection (the engine's layout).
	 */
	void ComputeEffectParticleRows(const EffectParticle& a_particle, const float* a_scaleAdjust, float a_vParams, const float* a_posAdjust,
		const float* a_viewProj, DrawConstants& a_out);

	/** @brief SetupTechnique's ScaleAdjust x and y and SetupGeometry's VParams, read now (engine reads). */
	void EffectParticleGlobals(float* a_scaleAdjust, float& a_vParams);

	/** @brief The engine's blend mode for an NiAlphaProperty's flags. */
	std::uint32_t EffectParticleBlendMode(std::uint16_t a_alphaFlags);

	/** @brief At install: the game half takes the effect particles into the frame ticket (TicketPart::EffectParticles). Native reads it. */
	void RegisterEffectParticlesCapture();

	/** @brief Native, render thread, at the main pass's blended draw: draws the frame ticket's effect particles. */
	void NativeEffectParticles();

	/** @brief Resolves a run's headers and t80 into a_run and a_constants. Null when resolved, else why not. Render thread. */
	const char* ResolveRunHeaders(Run& a_run, DrawConstants& a_constants);

	Api::Feature Feature();

	/** @brief Whether the family is on, which is graph mode (read at install). */
	bool Enabled();

	/** @brief a_observe: CS_DCLF_EFFECT_PARTICLES_OBSERVE, which compares the native constants with the engine's in guest. */
	void InstallHooks(bool a_observe);
	void PreflightHooks();

	namespace PrecipitationDraws
	{
		/** @brief Whether the anchor and runtime are up. False for good once the client failed. */
		bool Available();
		/** @brief Makes the client and queues its programs. Main thread. False while the render graph has no host yet. */
		bool Setup();
		/** @brief Whether a draw is taken now. False is logged once. */
		bool CanTake();
		/** @brief How the client reads the published id a bound header or slot exports. */
		Family::InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, or null when it cannot be built. */
		std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader);
		/** @brief Keeps a refused draw's imports and leases as long as a run's. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs the anchor with a_run's draws. False means they were not drawn, and that is logged. */
		bool Submit(std::shared_ptr<Run> a_run);
		std::string Status();
	}
}
