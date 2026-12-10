#pragma once

#include "RenderGraph/BufferRef.h"

// Sky, in graph mode: the render graph draws the engine's BSSkyShader passes in the main pass and the water reflection faces.
// Details are in docs/development/engine/sky.md.
// At the engine's sky batch the draws are computed from the passes the engine registered (SkyNative.cpp), and the engine's call
// finds nothing of the sky to draw (SkyHooks.cpp). An ORG pass at the Sky or SkyReflections anchor then draws the batch in engine
// order (SkyDraws.cpp). The cloud layers come right after in geometry group 13 and join the batch's run.
// Cloud Shadows keeps per-layer occlusion in its layer cubemaps, and layer L holds the occlusion of layers up to L. Graph cloud
// draws write the same layers.
// In graph mode the sun's occlusion query draw is the graph's too (docs/development/engine/occlusion-queries.md).

#include "Features/DrawcallLimitFix/Api/Feature.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawFamily.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawProgram.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Retire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DCLF::Features::Sky
{
	namespace Address
	{
		// FinishAccumulating's RenderBatches of the sky techniques (SE 99938, AE 106583).
		inline constexpr Engine::Offset kSkyBatch{ { 106583, 0x237 }, { 99938, 0x247 } };
		// FinishAccumulating's RenderPersistentPassList of geometry group 13, right after the sky batch. SE 0x1412caf54, AE 0x1414b3004.
		inline constexpr Engine::Offset kCloudGroup{ { 106583, 0x274 }, { 99938, 0x284 } };
		// Sun::SubmitOcclusionQuery's draw (SE 25799 +0xAD, AE 26353 +0xAF). Read back for the sun glare by Sun::UpdateOcclusionQueries.
		// SE 99958 at 0x1412ccad0, AE 106604 at 0x1414b4c00.
		inline constexpr Engine::Offset kSunOcclusionQuery{ { 106604 }, { 99958 } };
		// The post-resolve's last RenderBatches, the sun glare's (SE 99939 +0x616, AE 106584 +0x605, in FUN_1414b3390).
		inline constexpr Engine::Offset kGlareBatch{ { 106584, 0x605 }, { 99939, 0x616 } };
	}

	/** @brief The sun glare's pass id (raw technique 1, SunGlare), outside the sky batch's range. The post-resolve draws it last. */
	inline constexpr std::uint32_t kGlarePass = 0x5C006072;

	/** @brief The scene depth the main view imports for t17: the Z-prepass copy. */
	inline constexpr auto kSceneDepth = RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY;

	/** @brief The geometry group the cloud layers are registered into (accumulation hint 0x11). */
	inline constexpr std::uint32_t kCloudGeometryGroup = 13;

	/** @brief Cloud Shadows' layer cubemaps (CloudShadows::kMaxCloudLayers). */
	inline constexpr std::uint32_t kCloudLayers = 32;

	enum class View : std::uint8_t
	{
		Main,  // the main pass's GBuffer (the Sky anchor)
		Face,  // a water reflection face (the SkyReflections anchor)
		Sun,   // the sun's occlusion query draw into kMAIN (the EngineQueries anchor)
		Glare, // the sun glare over kMAIN at the post-resolve's end and over first person (the EngineDraws anchor)
		Count
	};

	/** @brief SkyOrgDraw in Sky.hlsl, 352 bytes. */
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
		std::uint32_t textures[4];  // t0-t2, then t26 (kSelfShadowFromOcclusion: the occlusion cubemap)
		std::uint32_t samplers[4];  // s0-s2
		Integrations::PhysicalSky::OrgHandles physSky;  // the run's, the same for every draw
	};
	static_assert(sizeof(DrawConstants) == 448, "SkyOrgDraw's layout");
	static_assert(offsetof(DrawConstants, vertexRef) == 288 && offsetof(DrawConstants, textures) == 320, "SkyOrgDraw's rows");

	/** @brief DrawConstants::textures[3] when self shadowing reads the occlusion cubemap. */
	inline constexpr std::uint32_t kSelfShadowFromOcclusion = ~0u;

	/** @brief ProgramKey::variant: SKY_ORG_FACES, the face's target alone, then Cloud Shadows' layer for a cloud draw. */
	inline constexpr std::uint32_t kVariantFaces = 1;

	struct Draw
	{
		Family::ProgramKey key;
		std::shared_ptr<const void> program;  // the RasterProgram
		// A face cloud draw writing Cloud Shadows' layer. Its occlusion is also drawn into the face's later layers with occlusionProgram.
		bool occlusion = false;
		std::int32_t layer = -1;
		std::shared_ptr<const void> occlusionProgram;
		std::uint32_t indexCount = 0;
		std::uint32_t stencilRef = 0;  // the shadow state's stencil reference (command list state, not the pipeline's)
		Family::Viewport viewport;
		DrawConstants constants{};
	};

	/**
	 * @brief The header texture registers the sky's pixel stage may read, in Sky.hlsl's EXTERN order.
	 * Exponential Height Fog's header pulls in t30 and t31.
	 */
	inline constexpr std::array<std::uint32_t, 4> kHeaderRegisters{ 76, 77, 30, 31 };
	inline constexpr std::array<GpuTextures::ViewKind, 4> kHeaderKinds{ GpuTextures::ViewKind::Texture2D, GpuTextures::ViewKind::Texture2D,
		GpuTextures::ViewKind::Cube, GpuTextures::ViewKind::Cube };

	/**
	 * @brief What a view's client is made for: the targets it imports once at setup.
	 * Headers and any t17 other than the prepass copy are read by heap index, resolved per batch.
	 */
	struct Shape
	{
		View view = View::Main;
		std::array<std::int32_t, 3> colours{ -1, -1, -1 };  // RE::RENDER_TARGET, the main pass's
		std::int32_t depth = -1;                            // RE::RENDER_TARGETS_DEPTHSTENCIL of the depth target
		bool cloudShadows = false;                          // Cloud Shadows' published occlusion is read (t25)
		bool clouds = false;                                // the cloud layers (geometry group 13) are the graph's when the group allows
		bool operator==(const Shape&) const = default;
	};

	/** @brief A batch's draws, as the anchor's pass records them. */
	struct Run
	{
		View view = View::Main;
		std::uint32_t face = 0;
		std::vector<Draw> draws;
		std::uint32_t sceneDepthIndex = GpuTextures::kInvalid;  // t17 when not kSceneDepth: its import, or a published id's index
		bool sceneDepthNull = false;                            // t17 is the depth target itself, or nothing: a null view
		std::array<std::uint32_t, 4> headerIndices{};           // kHeaderRegisters: imports, published ids' indices or null views
		Integrations::PhysicalSky::OrgHandles physSky{};        // Physical Sky's resources and samplers, latched with every draw
		std::uint64_t revision = 0;                             // what the recording depends on (SkyDraws.cpp, Run::Hash)
		Family::Owners owners;                                  // the textures' imports and the buffers' leases
		// View::Sun only. Whether the depth target is kPOST_ZPREPASS_COPY rather than kMAIN's.
		bool sunCopyDepth = false;
		std::int32_t query = -1;

		/** @brief What the recording depends on: everything but the latched values and counts (SkyDraws.cpp). */
		std::uint64_t Hash() const;
	};

	Api::Feature Feature();

	/** @brief Whether the family is on, which is graph mode (read at install). */
	bool Enabled();

	/**
	 * @brief A water reflection face's camera, computed from engine data without the engine's face render
	 * (perf-reflections.md): the cube camera's position, the face's orientation, its frustum and port.
	 */
	struct FaceView
	{
		std::uint32_t face = 0;
		RE::NiTransform world;               // the face camera's world transform
		RE::NiFrustum frustum;               // the cube camera's frustum
		std::array<float, 16> viewProj{};    // SetCameraData's view-projection, row-major (the shadow state's camera data)
		RE::NiPoint3 eye;                    // the camera position, also the face's posAdjust
		std::array<std::uint32_t, 4> rect{};  // the face's viewport
	};

	/**
	 * @brief Render thread. A face's sky run, drawn without the engine's face render. PrepareFace computes its draws from the Sky
	 * object list, before CS's reflection prepasses. Null, with a_why, means the engine renders the face.
	 */
	std::shared_ptr<Run> PrepareFace(const FaceView& a_view, std::string& a_why);

	/** @brief What CS's reflection prepasses bound for the faces: read once a frame, shared by its faces. */
	struct FaceInputs
	{
		bool readable = false;                         // false when one could not be read (logged)
		std::array<std::uint32_t, 4> headerIndices{};  // kHeaderRegisters
		Integrations::PhysicalSky::OrgHandles physSky{};
		Family::Owners owners;
	};
	/** @brief Reads the faces' inputs, after the reflection prepasses. */
	FaceInputs ReadFaceInputs();
	/** @brief Submits a prepared face at the SkyReflections anchor. False when it could not be drawn (logged). */
	bool SubmitFace(std::shared_ptr<Run> a_run, const FaceInputs& a_inputs);

	void InstallHooks();
	void PreflightHooks();

	/**
	 * @brief Native's sun occlusion query (SunQuery.cpp): what Sun::SubmitOcclusionQuery's gate reads, captured on the game thread after
	 * the game side took the last answer (as Sun::UpdateOcclusionQueries, which native does not call).
	 */
	struct SunQueryBlock
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::SunQuery;
		bool submit = false;            // the sun has its query geometry and the last results were read
		Snapshot::EngineRef geometry;  // the query geometry, held
		bool operator==(const SunQueryBlock&) const = default;
	};

	/** @brief Game side: the sun's query geometry now, or null. */
	RE::BSGeometry* SunQueryGeometryNow();

	/**
	* @brief The main pass's sky batch in native's RenderWorld, at the pre-resolve's sky techniques (SE 99938 +0x247, AE 106583 +0x237):
	* the sky root's draws with their cloud layers, with no engine call. a_flags are the pre-resolve's render flags. Render owner.
	*/
	void MainBatch(RE::BSShaderAccumulator* a_accumulator, std::uint32_t a_flags);

	/**
	 * @brief Native, render thread: Main::RenderWorld's sun occlusion draw (the engine's Sun::SubmitOcclusionQuery(1, ...)) into CS's own
	 * query slot, tagged a_tag (the snapshot id). Skipped while the last answer has not reached the game side. The world camera's data is
	 * already the frame's (inside RenderWorld), so no camera is set. The draw reads the sun the frame's ticket took (TicketPart::SkyRoot)
	 * while it is still the block's query geometry.
	 */
	void SubmitSunQuery(RE::BSShaderAccumulator* a_accumulator, const SunQueryBlock& a_block, std::uint64_t a_tag);

	/**
	 * @brief Native, render thread, inside a native RenderWorld point: the sun glare's draw (BuildGlare) at the EngineDraws anchor, as
	 * the post-resolve's last RenderBatches (0x5C006072) and first person's glare draw make it. Nothing is drawn while the glare's node
	 * is hidden.
	 */
	void SubmitGlare(RE::BSShaderAccumulator* a_accumulator);

	/** @brief Registers the sun query's capture. */
	void InstallSunQuery();

	namespace SkyDraws
	{
		/** @brief Whether the anchors and runtime are up. False for good once a client failed. */
		bool Available();
		/** @brief Makes both views' clients for their predicted shapes and queues their programs. Main thread. */
		bool Setup();
		/** @brief Whether a_shape's batch is taken now. False is logged once per reason, and the engine draws the batch. */
		bool CanTake(const Shape& a_shape);
		/** @brief How a_view's client reads the published id a bound header or t17 exports. */
		Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, or null. a_building is set true when null means it is still building on the program service. */
		std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		/** @brief Changes when a program Program returned may be replaced (Family::EngineDrawPrograms::Epoch), so a kept one is dropped. */
		std::uint64_t ProgramEpoch();
		/** @brief Keeps a batch's imports and leases alive when it ran nothing, so the next batches find them. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs a_run's anchor. False means its draws were not drawn, and that is logged. */
		bool Submit(std::shared_ptr<Run> a_run);
		/** @brief Whether the graph answers the sun's occlusion queries. */
		bool HasSunClient();
		/** @brief Whether a run of the sun's anchor now would draw. False is logged once. */
		bool CanTakeSun();
		/** @brief Whether the glare's client is registered and a run of its anchor now would draw. */
		bool CanTakeGlare();
		std::string Status();
	}
}
