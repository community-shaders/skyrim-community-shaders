#pragma once

#include "RenderGraph/BufferRef.h"

// The render graph draws the engine's BSSkyShader passes in the main pass, the water reflection faces and the sun's occlusion query.
// SkyNative.cpp computes the draws from the sky root, SkyBatches.cpp gathers a run at the driver's sky points, and SkyDraws.cpp records
// it in engine order. Cloud draws also write Cloud Shadows' cubemaps.

#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "Snapshot/ShadowCameras.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DCLF::Features::Sky
{
	/** @brief The scene depth the main view imports for t17: the Z-prepass copy. */
	inline constexpr auto kSceneDepth = RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY;

	/** @brief Cloud Shadows' layer cubemaps (CloudShadows::kMaxCloudLayers). */
	inline constexpr std::uint32_t kCloudLayers = 32;

	enum class View : std::uint8_t
	{
		Main,   // the main pass's GBuffer (the Sky anchor)
		Face,   // a water reflection face (the SkyReflections anchor)
		Sun,    // the sun's occlusion query draw into kMAIN (the EngineQueries anchor)
		Glare,  // the sun glare over kMAIN at the post-resolve's end and over first person (the EngineDraws anchor)
		Count
	};

	/** @brief SkyOrgDraw in Sky.hlsl. */
	struct DrawConstants
	{
		float worldViewProj[16];
		float world[16];
		float previousWorld[16];
		float eyePosition[3];
		float vParams;
		float blendColor[12];
		float texCoordOff[2];
		float pParams[2];
		float alphaTestRef;
		std::uint32_t extraShaderDescriptor;
		std::uint32_t padding[2];
		RenderGraph::BufferRef vertexRef;  // the vertex buffer view ref the vertex stage pulls through
		RenderGraph::BufferRef indexRef;   // the index buffer's
		std::uint32_t vertexLayout[2];
		std::uint32_t vertexStride;
		std::uint32_t firstIndex;
		std::uint32_t textures[4];                          // t0-t2, then t26 (kSelfShadowFromOcclusion: the occlusion cubemap)
		std::uint32_t samplers[4];                          // s0-s2
		Integrations::PhysicalSky::LatchedHandles physSky;  // the run's, the same for every draw
	};
	static_assert(sizeof(DrawConstants) == 448, "SkyOrgDraw's layout");
	static_assert(offsetof(DrawConstants, vertexRef) == 288 && offsetof(DrawConstants, textures) == 320, "SkyOrgDraw's rows");

	/** @brief DrawConstants::textures[3] when self shadowing reads the occlusion cubemap. */
	inline constexpr std::uint32_t kSelfShadowFromOcclusion = ~0u;

	/** @brief ProgramKey::variant: SKY_ORG_FACES, the face's target alone, then a Cloud Shadows cubemap for a cloud draw. */
	inline constexpr std::uint32_t kVariantFaces = 1;

	/**
	 * @brief Offsets in a sky-object effect's latched bytes (Draw::effect): Effect.hlsl's EffectOrgDraw, then its FrameBuffer rows, then a
	 * skinned effect's bone rows (OrgBoneRow).
	 */
	inline constexpr std::uint32_t kEffectFrameAt = 752;
	inline constexpr std::uint32_t kEffectBonesAt = kEffectFrameAt + 720;

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;  // the RasterProgram
		// A face's cloud draw, which also writes Cloud Shadows' cubemap of all clouds. With Physical Sky, occlusionProgram draws it into the
		// cubemaps of its layer and each later one, with the face masked.
		bool occlusion = false;
		std::int32_t layer = -1;
		std::shared_ptr<const void> occlusionProgram;
		std::uint32_t indexCount = 0;
		std::uint32_t stencilRef = 0;  // the shadow state's stencil reference (command list state, not the pipeline's)
		Family::Viewport viewport;
		DrawConstants constants{};
		// A sky-object effect's bytes, latched at effectOffset after every draw's constants (Submit). Empty for a sky draw.
		std::vector<std::byte> effect;
		std::uint32_t effectOffset = 0;
	};

	/** @brief The header texture registers the pixel stage may read, in Sky.hlsl's EXTERN order. Exponential Height Fog's header adds t30 and t31. */
	inline constexpr std::array<std::uint32_t, 4> kHeaderRegisters{ 76, 77, 30, 31 };
	inline constexpr std::array<GpuTextures::ViewKind, 4> kHeaderKinds{ GpuTextures::ViewKind::Texture2D, GpuTextures::ViewKind::Texture2D,
		GpuTextures::ViewKind::Cube, GpuTextures::ViewKind::Cube };

	/** @brief A batch's draws, as the anchor's pass records them. */
	struct Run
	{
		View view = View::Main;
		std::uint32_t face = 0;
		std::array<std::uint32_t, 4> rect{};  // View::Face only: the face's viewport, which is cleared before its draws
		std::array<float, 4> clear{};         // to this colour
		std::vector<Draw> draws;
		std::uint32_t sceneDepthIndex = GpuTextures::kInvalid;  // t17 when not kSceneDepth: the published id's index
		std::array<std::uint32_t, 4> headerIndices{};           // kHeaderRegisters: imports, published ids' indices or null views
		Integrations::PhysicalSky::LatchedHandles physSky{};    // Physical Sky's resources and samplers, latched with every draw
		std::uint64_t revision = 0;                             // what the recording depends on (SkyDraws.cpp, Run::Hash)
		std::uint32_t latchBytes = 0;                           // every draw's constants, then the effects' bytes (Submit)
		Family::Owners owners;                                  // the textures' imports and the buffers' leases

		/** @brief Covers everything but the latched values and counts. */
		std::uint64_t Hash() const;
	};

	Api::Feature Feature();

	/** @brief A water reflection face, with the camera the engine's face render sets in its steady state. */
	struct FaceView
	{
		std::uint32_t face = 0;
		RE::NiTransform world;                // the face camera's. Its translation is the eye and the face's posAdjust
		ShadowCameras::Camera camera;         // SetCameraData's matrices
		std::array<std::uint32_t, 4> rect{};  // the face's viewport
		std::array<float, 4> clear{};         // what a face without a sky shows
		bool noSky = false;                   // bReflectSky is off
	};

	/** @brief What CS's reflection prepasses bound, read once a frame for all faces. */
	struct FaceInputs
	{
		bool readable = false;                         // false when one could not be read (logged)
		std::array<std::uint32_t, 4> headerIndices{};  // kHeaderRegisters
		Integrations::PhysicalSky::LatchedHandles physSky{};
		Family::Owners owners;
	};
	FaceInputs ReadFaceInputs();

	/**
	 * @brief Render thread, after CS's reflection prepasses: clears a face and draws its sky at the SkyReflections anchor. Where the sky shows
	 * nothing, as in an interior, only the clear is left. A face not drawn, with a_why, keeps its last picture.
	 */
	Family::PassResult DrawFace(const FaceView& a_view, const FaceInputs& a_inputs, std::string& a_why);

	/** @brief Game side: the sun's query geometry now, or null. */
	RE::BSGeometry* SunQueryGeometryNow();

	/** @brief Render owner: the main pass's sky batch and cloud layers, at the pre-resolve's sky techniques (SE 99938 +0x247, AE 106583 +0x237). */
	void MainBatch();

	/**
	 * @brief Render thread: publishes the newest answer the GPU has given, then makes Main::RenderWorld's sun occlusion draw, once for each
	 * snapshot (a_snapshot is its id). A frame whose ticket has no sun draws nothing.
	 */
	void SubmitSunQuery(std::uint64_t a_snapshot);

	/** @brief One answered sun query. Queries are numbered as they are drawn. 0 is none. */
	struct SunAnswer
	{
		std::uint32_t query = 0;
		std::uint32_t samples = 0;
	};

	/**
	 * @brief Render thread, inside a point of the driver's RenderWorld: the sun glare, as the post-resolve's last RenderBatches (0x5C006072) and
	 * first person draw it.
	 */
	void SubmitGlare();

	/** @brief At install: each world snapshot's capture takes the last answer, as Sun::UpdateOcclusionQueries does, which the driver does not call. */
	void InstallSunQuery();

	namespace SkyDraws
	{
		/** @brief Makes every view's client and queues their programs. Main thread, at CS's setup. */
		void Setup();
		Family::Client<Run, View>& Clients();
		Family::EngineDrawPrograms& Programs();
		/** @brief The Effect.hlsl programs, for the sky-object effects. */
		Family::EngineDrawPrograms& Effects();
		/** @brief Render thread: takes the sun counts whose GPU work is done. Nothing waits. */
		void PollSun();
		/** @brief Any thread: the newest answer, and the last query drawn. Read in this order, the query is never the older one. */
		SunAnswer LastSunAnswer();
		std::uint32_t LastSunQuery();
		/** @brief Lays out the run's latch and submits it to its client. */
		bool Submit(std::shared_ptr<Run> a_run);
	}
}
