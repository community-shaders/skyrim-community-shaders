#pragma once

#include "RenderGraph/BufferRef.h"

// Sky, in graph mode: the render graph draws the engine's BSSkyShader passes in the main pass and the water reflection faces.
// Details are in docs/development/engine/sky.md.
// The draws of the sky and its cloud layers are computed from the sky root (SkyNative.cpp) at the driver's sky points
// (SkyBatches.cpp). An ORG pass at the Sky or SkyReflections anchor then draws the batch in engine order (SkyDraws.cpp).
// Cloud Shadows keeps per-layer occlusion in its layer cubemaps, and layer L holds the occlusion of layers up to L. Graph cloud
// draws write the same layers.
// The sun's occlusion query draw is the graph's too (docs/development/engine/occlusion-queries.md).

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Retire.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace DCLF::Features::Sky
{
	/** @brief The sun glare's pass id (raw technique 1, SunGlare), outside the sky batch's range. The post-resolve draws it last. */
	inline constexpr std::uint32_t kGlarePass = 0x5C006072;

	/** @brief The scene depth the main view imports for t17: the Z-prepass copy. */
	inline constexpr auto kSceneDepth = RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY;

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

	/**
	 * @brief A sky-object effect's latched bytes (Draw::effect): Effect.hlsl's EffectOrgDraw (MenuViews' EffectSceneConstants), then its
	 * FrameBuffer rows from this offset.
	 */
	inline constexpr std::uint32_t kEffectFrameAt = 752;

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
		// A sky-object effect's draw (an Effect.hlsl program): its bytes (kEffectFrameAt), latched after every draw's constants at
		// effectOffset, which Submit sets. Empty for a sky draw, whose program reads constants.
		std::vector<std::byte> effect;
		std::uint32_t effectOffset = 0;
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
		std::uint32_t latchBytes = 0;                           // every draw's constants, then the effects' bytes (Submit)
		Family::Owners owners;                                  // the textures' imports and the buffers' leases
		// View::Sun only. Whether the depth target is kPOST_ZPREPASS_COPY rather than kMAIN's.
		bool sunCopyDepth = false;
		std::int32_t query = -1;

		/** @brief What the recording depends on: everything but the latched values and counts (SkyDraws.cpp). */
		std::uint64_t Hash() const;
	};

	Api::Feature Feature();

	/**
	 * @brief A water reflection face's camera, computed from engine data without the engine's face render
	 * (its steady state): the cube camera's position, the face's orientation, its frustum and port.
	 */
	struct FaceView
	{
		std::uint32_t face = 0;
		RE::NiTransform world;               // the face camera's world transform
		RE::NiFrustum frustum;               // the cube camera's frustum
		std::array<float, 16> view{}, proj{};  // SetCameraData's view and projection, row-major
		std::array<float, 16> viewProj{};    // SetCameraData's view-projection, row-major (the shadow state's camera data)
		RE::NiPoint3 eye;                    // the camera position, also the face's posAdjust
		std::array<std::uint32_t, 4> rect{};  // the face's viewport
	};

	/**
	 * @brief Render thread. A face's sky run, drawn without the engine's face render. PrepareFace computes its draws from the Sky
	 * object list, before CS's reflection prepasses. Null, with a_why, when the face cannot be drawn now. A run without draws when the
	 * sky shows nothing in the face: it is not to be submitted, and the caller clears the face, which a run's first draw does otherwise.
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

	/**
	 * @brief The frame driver's sun occlusion query (SunQuery.cpp): what Sun::SubmitOcclusionQuery's gate reads, captured on the game thread after
	 * the game side took the last answer (as Sun::UpdateOcclusionQueries, which the driver does not call).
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
	* @brief The main pass's sky batch in the driver's RenderWorld, at the pre-resolve's sky techniques (SE 99938 +0x247, AE 106583
	* +0x237): the sky root's draws with their cloud layers. Render owner.
	*/
	void MainBatch();

	/**
	 * @brief Render thread: Main::RenderWorld's sun occlusion draw (the engine's Sun::SubmitOcclusionQuery(1, ...)) into CS's own
	 * query slot, tagged a_tag (the snapshot id). Skipped while the last answer has not reached the game side. The draw reads the sun the
	 * frame's ticket took (TicketPart::SkyRoot) while it is still the block's query geometry.
	 */
	void SubmitSunQuery(const SunQueryBlock& a_block, std::uint64_t a_tag);

	/**
	 * @brief Render thread, inside a point of the driver's RenderWorld: the sun glare's draw (BuildGlare) at the EngineDraws anchor, as
	 * the post-resolve's last RenderBatches (0x5C006072) and first person's glare draw make it. Nothing is drawn while the glare's node
	 * is hidden.
	 */
	void SubmitGlare();

	/** @brief Registers the sun query's capture. */
	void InstallSunQuery();

	namespace SkyDraws
	{
		/** @brief Makes every view's client and queues their programs. Main thread, at CS's setup. */
		void Setup();
		/** @brief Whether a_view's batch is taken now. A tap error when not. */
		bool CanTake(View a_view);
		/** @brief How a_view's client reads the published id a bound header or t17 exports. */
		Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index);
		/** @brief The program for a key, or null. a_building is set true when null means it is still building on the program service. */
		std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		/** @brief Changes when a program Program returned may be replaced (Family::EngineDrawPrograms::Epoch), so a kept one is dropped. */
		std::uint64_t ProgramEpoch();
		/** @brief The Effect.hlsl program for a sky-object effect's key, or null, as Program. */
		std::shared_ptr<const void> EffectProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building = nullptr);
		/** @brief Keeps a batch's imports and leases alive when it ran nothing, so the next batches find them. */
		void Keep(Family::Owners&& a_owners);
		/** @brief Runs a_run's anchor. False means its draws were not drawn, and that is logged. */
		bool Submit(std::shared_ptr<Run> a_run);
		std::string Status();
	}
}
