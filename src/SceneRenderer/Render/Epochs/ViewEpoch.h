#pragma once

// Views drawn by epochs of their own: the reflection's faces and first person. Captured and committed on the render thread, with
// shapes from the revision producer. Features include this header.

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Main/FrameLayout.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Payload/Latched.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Revision/Epochs.h"
#include "Snapshot/ShadowCameras.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <Render/LatchBlock.h>
#include <Render/RenderGraph/RenderGraphExtension.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <rhi.h>

#include <d3d11.h>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace SceneRenderer
{
	struct SceneTables;
}

namespace SceneRenderer::Draws
{
	class FrameBlockViews;  // Resources/FrameSlots.h

	/*
	 * View epochs cull the frame's scene list with each face's own camera, frustum only. The water reflection's shape always has all six
	 * cube faces, and a face an update skips culls nothing, so recordings hold across updates. First person draws a depth epoch into the
	 * main depth and a colour epoch into kMAIN and the motion vectors, with depth range [0, f1stPersonFarDepthRange].
	 */
	constexpr std::uint32_t kMaxViewFaces = Api::kMaxViewFaces;
	// A face's VS_PerFrame (b12, VS and PS) as the engine writes it for the view's camera.
	constexpr std::uint32_t kViewBlockBytes = 1024;
	static_assert(kViewBlockBytes % 256 == 0);  // pushed per face, 16-byte aligned for the descriptor-buffer model's pointer loads

	/** @brief A registered view's shape and its set. */
	struct ViewTraits : Api::ViewShape
	{
		ViewKind kind;
	};
	/** @brief Whether the set has stage a_key, so its pass is made. */
	bool HasViewStage(const ViewTraits& a_traits, std::string_view a_key);
	const ViewTraits& TraitsOf(ViewKind a_kind);

	/**
	 * @brief Whether a view uses its own frame constants instead of the main resources', as the reflection's faces do. First person draws
	 * into the main targets, so it reads the main frame's lights and textures. Its camera block (b12) is its own either way: late look may
	 * have turned the main view's, and the arms must stay locked to the screen.
	 */
	inline bool OwnsFrameConstants(const ViewTraits& a_traits) { return !a_traits.OverMainView(); }
	/** @brief Whether a view's draws take the frame's local shadow lights. A view over the main targets shades with the main frame's lights. */
	inline bool TakesShadowVolumes(const ViewTraits& a_traits) { return a_traits.OverMainView(); }

	/** @brief A view's latch block layout per run. */
	struct ViewLatchLayout
	{
		std::uint32_t faces = 1;
		std::uint32_t slots = 0;    // pipeline slots the map holds a word for
		std::uint32_t buckets = 0;  // entries a face's table holds
		std::uint32_t faceBytes = kViewBlockBytes;
		std::uint32_t frameBytes = 0;     // none when drawing with the main frame constants
		std::uint32_t shadowVolumes = 0;  // local shadow light volumes the block holds, none unless TakesShadowVolumes
		static ViewLatchLayout Initial(const ViewTraits& a_traits)
		{
			return { a_traits.faces, 64, 4, a_traits.trees ? Extensions::DrawFamilyFaceBytes() : kViewBlockBytes, 0,
				TakesShadowVolumes(a_traits) ? kInitialShadowVolumes : 0u };
		}
		std::uint32_t MapOffset() const { return faces * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)); }
		std::uint32_t TableOffset(std::uint32_t a_face) const { return MapOffset() + slots * 4 + a_face * buckets * 8; }
		// Laid out as the main latch's.
		std::uint32_t ShadowVolumeOffset() const { return (TableOffset(faces) + 15u) & ~15u; }
		std::uint32_t FaceOffset(std::uint32_t a_face) const
		{
			const std::uint32_t volumes = ShadowVolumeOffset() + (shadowVolumes ? SunRegionBytes<GpuShadowVolume>(shadowVolumes) : 0u);
			return ((volumes + 255u) & ~255u) + a_face * faceBytes;
		}
		std::uint32_t FrameOffset() const { return (FaceOffset(faces) + 255u) & ~255u; }
		std::uint32_t Bytes() const { return frameBytes ? FrameOffset() + frameBytes : FaceOffset(faces); }
		bool operator==(const ViewLatchLayout&) const = default;
	};

	/** @brief What a view's epoch passes record against. Per-frame values are in its latch. */
	struct ViewFrame
	{
		ViewKind kind;
		rhi::DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		IndirectState indirect{};  // the version holds these
		std::shared_ptr<const org::LatchBlock> latch;
		std::uint32_t width = 0, height = 0;  // a face's render area
		float depthRange = 1.0f;              // the viewport's maximum depth
		std::uint32_t sequenceDraws = 0;      // a face's range of the sequences
		// Pipeline slots that share a pipeline pair, and their range of a face's sequences.
		struct Bucket
		{
			rhi::PipelineHandle depth{}, colour{};
			std::uint32_t first = 0, capacity = 0;
			bool operator==(const Bucket&) const = default;
		};
		std::vector<Bucket> buckets;
		bool forward = false;  // it has blended slots, which the CPU pipeline draws, so they have no bucket
		// Per face, the frame push words with VS and PS b12 pointing at the face's block.
		std::vector<std::array<std::uint32_t, kFramePushWords>> push;
		std::shared_ptr<FrameTextureTables> frameTextures;  // of the record the push words name (FrameBlockViews::textures)
		// Per draw family, its per-face forward pipeline and signature, and the cull's groups.
		struct Faces
		{
			rhi::PipelineHandle pipeline{};
			rhi::CommandSignatureHandle signature{};
			std::uint32_t groups = 0;
			bool operator==(const Faces&) const = default;
		};
		std::array<Faces, Extensions::kDrawFamilies> faces;
		// Unwritten copies are zeroed apart from the faces' values.
		static constexpr std::size_t kFrameList = 2;
		std::array<LatchedList, 3> latched;
		ViewLatchLayout latchLayout;
		// Each pipeline slot's bucket.
		std::shared_ptr<const std::vector<std::uint32_t>> map;

		/** @brief The shape's field list (ShapeFields.h). The structured binding doesn't compile until a new member is added here. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [kind_, resourceHeap_, samplerHeap_, indirect_, latch_, width_, height_, depthRange_, sequenceDraws_, buckets_, forward_, push_, frameTextures_,
				faces_, latched_, latchLayout_, map_] = *this;
			return std::make_tuple(FieldOf("kind", kind_), FieldOf("latch", latch_), FieldOf("resourceHeap", resourceHeap_), FieldOf("samplerHeap", samplerHeap_),
				FieldOf("width", width_), FieldOf("height", height_), FieldOf("depthRange", depthRange_),
				FieldOf("sequenceDraws", sequenceDraws_), FieldOf("latched", latched_), FieldOf("buckets", buckets_),
				FieldOf("push", push_), FieldOf("frameTextures", frameTextures_), FieldOf("forward", forward_), FieldOf("faces", faces_), FieldOf("indirect", indirect_),
				FieldOf<Contents>("map", map_), FieldOf<Implied>("latchLayout", latchLayout_));
		}
		bool SameShape(const ViewFrame& o) const { return !DifferingField(*this, o); }
	};

	/** @brief A view's graph resources. The revision producer grows its buffers. */
	struct ViewResources
	{
		const ViewTraits* traits = nullptr;
		std::shared_ptr<Resources> main;
		Versioned sequences;
		std::shared_ptr<org::Buffer> count;
		// Face f's words start at f times the latch layout's buckets, so one scan writes every face's counts.
		Versioned bucketCounts;
		std::shared_ptr<org::Buffer> blocks;
		std::uint64_t blocksAddress = 0;
		// Laid out like the main frame slots. Null for first person, which uses the main resources'.
		std::shared_ptr<org::Buffer> frameConstants;
		std::uint64_t frameConstantsAddress = 0;
		RenderGraph::BufferRef frameConstantsRef;
		// The pass-wide block table per face, with the face's camera block at b12.
		std::shared_ptr<const FrameBlockViews> frameBlocks;
		bool sharedLightZeroed = false;
		// Copies of the main pass's frame buffers, filled by the commit. Replaced whole because the revision producer reads them.
		org::async::PublishedValue<const std::vector<FrameBuffer>> frameBuffers;
		// Reflection: DCLF's depth, cleared per face. First person: kPOST_ZPREPASS_COPY, which AE 107129 binds as its depth (target 7).
		std::shared_ptr<org::PixelBuffer> depth;
		FrameAnchors::Texture target;
		ID3D11Texture2D* targetTexture = nullptr;
		std::uint32_t width = 0, height = 0;
		// The faces' own depth format.
		rhi::Format depthFormat = rhi::Format::Unknown;
		// Per family and face, a row and a visible list.
		std::array<std::array<std::shared_ptr<org::Buffer>, kMaxViewFaces>, Extensions::kDrawFamilies> faceRows;
		std::array<std::array<Versioned, kMaxViewFaces>, Extensions::kDrawFamilies> faceLists;
		std::array<std::array<RenderGraph::BufferRef, kMaxViewFaces>, Extensions::kDrawFamilies> faceRowsRef{};
		// Passes are redeclared at the view's own import, never mid-frame.
		bool rebuildPending = false;
		std::shared_ptr<const ComputeProgram> buildDraws;
	};

	struct BuildState;
	struct ViewBuild;
	struct SceneBuffers;

	/** @brief Null when the view is not made. */
	std::unique_ptr<org::IRenderGraphExtension> MakeViewExtension(std::shared_ptr<const BuildState> a_build, ViewKind a_kind);
	std::span<const Api::PassDef> ViewPassDefs();
	/** @brief At graph build, whether a view's passes can be added, in its own epochs or hosted by a main epoch. */
	bool ViewPassesReady(const ViewBuild& a_view, const Resources& a_main);
	/** @brief The targets of a view's latched copies, for the epoch that declares them: its own or the hosting main epoch. */
	std::vector<LatchedTarget> ViewLatchedTargets(const ViewBuild& a_view, const SceneBuffers& a_scene);

	struct ViewPlan
	{
		std::vector<std::uint32_t> map;
		std::vector<ViewFrame::Bucket> buckets;
		std::uint32_t draws = 0;  // per face, all buckets
		bool forward = false;     // ViewFrame::forward
	};
	void PlanViewBuckets(const ViewTraits& a_traits, const MainLayout& a_main, const Lookups& a_lookups, const IndirectState& a_indirect,
		std::span<const rhi::PipelineHandle> a_slotPipelines, std::span<const std::uint8_t> a_forwardSlots, ViewPlan& a_out);

	/** @brief A view's latch and the zeros its latched copies take. */
	struct ViewLatches
	{
		std::shared_ptr<const org::LatchBlock> latch, zeros;
		ViewLatchLayout layout;
	};

	struct ViewShapeInputs
	{
		rhi::DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		IndirectState indirect{};
		ViewPlan plan;
		std::uint32_t sequenceDraws = 0;  // at least plan.draws
		const ViewLatches* latches = nullptr;
		std::uint64_t frameConstantsAddress = 0;
		RenderGraph::BufferRef frameConstantsRef;
		std::shared_ptr<const FrameBlockViews> frameBlocks;  // the frame constants' block tables
		std::vector<LatchedCopy> frameCopies;
		std::uint32_t width = 0, height = 0;
		float depthRange = 1.0f;
		// Per draw family. An invalid pipeline means none.
		struct Faces
		{
			rhi::PipelineHandle pipeline{};
			rhi::CommandSignatureHandle signature{};
			std::uint32_t units = 0;
		};
		std::array<Faces, Extensions::kDrawFamilies> faces;
	};
	std::shared_ptr<ViewFrame> MakeViewShape(const ViewResources& a_resources, const ViewShapeInputs& a_in);

	/**
	 * @brief The view's forward key for a pipeline slot, false for a slot it does not draw (a_leftOut: bit = lighting technique). Unless
	 * two-sided, faces cull front faces and first person back faces.
	 */
	bool ViewForwardKey(ViewKind a_kind, const SceneTables& a_tables, std::size_t a_slot, std::uint64_t a_leftOut, ForwardPipelineKey& a_key);
	/** @brief Per pipeline slot, its forward pipeline for a_targets. None for a technique in a_leftOut or while a_on is false. */
	void ViewPipelinesOf(ViewKind a_kind, const PipelineCatalog* a_catalog, const SceneTables& a_tables, const ForwardTargets& a_targets, bool a_on,
		std::uint64_t a_leftOut, std::vector<rhi::PipelineHandle>& a_slots);
	/** @brief Marks first person's slots with a RasterForward key, excluding refraction. None while a_on is false. */
	void ViewForwardSlotsOf(const SceneTables& a_tables, bool a_on, std::vector<std::uint8_t>& a_slots);

	struct PreviousCamera
	{
		std::array<float, 16> viewProjUnjittered{};
		RE::NiPoint3 eye;
	};
	/**
	 * @brief Builds VS_PerFrame (b12) for a camera as the engine's SetCameraData does, with the frame's jitter when a_jitter. Without
	 * a_previous, c16 and c41 are zero, as for a reflection face.
	 */
	void PerFrameBlock(const DCLF::ShadowCameras::Camera& a_camera, std::span<const std::byte> a_frame, bool a_jitter, const PreviousCamera* a_previous, std::byte* a_out);
	/** @brief The frame camera's block, in VS_PerFrame's layout. */
	std::span<const std::byte> FrameBlockNow();

	/** @brief Per draw family, empty for one without faces. */
	using ViewFamilyRows = std::array<std::span<const std::byte>, Extensions::kDrawFamilies>;

	struct ViewFace
	{
		bool drawn = false;
		std::span<const std::byte> block;  // written when not empty
		std::array<float, 16> viewProj{};
		RE::NiPoint3 eye;
	};

	struct ViewInputs
	{
		std::shared_ptr<ViewResources> resources;
		ForwardTargets targets;
		std::uint32_t width = 0, height = 0;
		float depthRange = 1.0f;
		std::uint64_t techniquesLeftOut = 0;  // lighting techniques (bit = technique) the view does not draw
		bool operator==(const ViewInputs&) const = default;
	};
}

namespace SceneRenderer
{
	/** @brief A view's frame state. Render thread, except where noted: the scene lane reads laneTargets, never `targets`. */
	struct ViewEpochState
	{
		ForwardTargets targets;
		org::async::PublishedValue<const ForwardTargets> laneTargets;  // null until the first targets
		std::shared_ptr<Draws::ViewResources> resources;
		FrameAnchors::Texture ownedTarget;  // IndirectDraws::SetViewOwnedTarget
		bool setupFailed = false;
		bool covered = false;  // decided at frame start, before anything reads it
		// The engine's viewport depth range, a revision input. 0 until the view's work sets one.
		float depthRange = 0.0f;
		// Per draw family of a trees view.
		struct FamilyFaces
		{
			rhi::PipelineHandle pipeline{};
			bool ready = false;
			// An exterior needs the pipeline and it is still to come, or it cannot be built. Written by the game half, read by the render side.
			std::atomic<bool> building{ false }, failed{ false };
			std::vector<std::byte> row, faceRow, faceHeader;
		};
		std::array<FamilyFaces, Extensions::kDrawFamilies> faces;
		// Whether a family's face draws are DCLF's this frame.
		std::array<bool, Extensions::kDrawFamilies> facesOwned{};
		// The roots (Api::ViewRootBit) the view's engine update added. A family of any other root draws nothing in the faces.
		std::uint32_t rootsShown = ~0u;
		// Lighting techniques (bit = technique) not drawn, a revision input. The scene lane reads it.
		std::atomic<std::uint64_t> techniquesLeftOut{ 0 };
		// The last ResolveViewPipelines and all it depends on.
		struct ResolvedPipelines
		{
			std::uint32_t tablesGeneration = 0;
			std::uint64_t pipelinesStamp = 0, catalogRevision = 0, leftOut = 0;
			ForwardTargets targets;
			std::vector<std::uint64_t> used;
			std::vector<std::uint8_t> wanted;
			IndirectDraws::ViewPipelineCounts counts;
		};
		std::optional<ResolvedPipelines> resolved;
		// DrawPipelines::PostUsedForwardKeys, for the slots and the faces.
		ankerl::unordered_dense::set<ForwardPipelineKey, ForwardPipelineKeyHash> forwardKeys;
		std::vector<ForwardPipelineKey> faceKeys;
		// Frame textures (t16 up) of its last commit.
		std::array<std::uint32_t, kTextureRegisters> frameTextures{};
	};
}
