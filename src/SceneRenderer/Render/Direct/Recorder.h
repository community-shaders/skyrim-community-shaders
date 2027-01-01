#pragma once

// The CPU-driven pipeline's recorder: direct indexed draws from CulledBatches, binding a pipeline only when the lane's bucket changes.
// Colour and depth lists push the sequence's push words to the key's own pipeline, others push its address and object word to a pulled one.
// It reads only immutable inputs, so any thread may record its own list.

#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/Direct/Direct.h"

#include <ORGModuleServices/Passes/IndirectRuns.h>
#include <rhi.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer
{
	struct IndirectState;
	struct ShadowIndirectState;
	struct BindlessPlacement;
}

namespace org::services
{
	class BumpArena;
}

namespace SceneRenderer::Direct
{
	using CullArena = org::services::BumpArena;

	/** @brief The fields of an object's placement row the forward sort reads. */
	struct ForwardSortRow
	{
		float forwardSort[4];  // BindlessPlacement::forwardSort
		float bound[4];        // BindlessPlacement::bound
	};

	/** @brief A frame's forward sort rows by object, filled by its upload job. The frame slot and the job share it. */
	struct ForwardRows
	{
		std::vector<ForwardSortRow> rows;
		// Stored after the rows. The frame's culls start later in the same job, so a sort after them finds it set unless the job failed.
		std::atomic<bool> filled{ false };
	};

	ForwardSortRow ForwardSortRowOf(const BindlessPlacement& a_row);

	/**
	 * @brief One draw in a frame slot's draw buffer, after its record's prefix (IndirectDrawPrefix). D3D12's SV_InstanceID ignores the first
	 * instance, so below Shader Model 6.8 its signature writes the prefix's instance word into kDrawPushInstance. With bound rows the colour
	 * draws' signature binds the prefix's rows.
	 */
	struct IndirectDraw
	{
		std::uint32_t indexCount;
		std::uint32_t instanceCount;
		std::uint32_t firstIndex;
		std::int32_t vertexOffset;
		std::uint32_t firstInstance;
		std::uint32_t sequence;    // the resident sequence's index
		std::uint32_t objectWord;  // with its per-frame bits
	};
	static_assert(sizeof(IndirectDraw) == kIndirectDrawBytes && offsetof(IndirectDraw, sequence) == 20);  // must match DCLFDrawSequence

	/** @brief An indirect draw signature that names its layout's root signature. */
	struct LayoutSignature
	{
		rhi::PipelineLayoutHandle layout{};
		rhi::CommandSignaturePtr signature;
	};

	/** @brief A frame slot's draw buffer. */
	struct IndirectBuffer
	{
		rhi::CommandSignatureHandle signature{};  // the plain one, for every layout
		// D3D12 below Shader Model 6.8: one instance word signature per layout, else empty. Many threads record at once, so all are made
		// before the first recording.
		std::span<const LayoutSignature> layoutSignatures;
		// With bound rows, for passes whose pipelines may read them (BindsRows). Starts at a record's first byte.
		rhi::CommandSignatureHandle rowsSignature{};
		std::uint64_t argumentsOffset = 0;  // the plain signature starts past the prefix
		rhi::ResourceHandle buffer{};
		RenderGraph::BufferRef ref;  // the first IndirectDraw's, for the pulled stages
		// Batches whose draws don't fit draw directly, and the slot's next frame gets a larger buffer.
		std::byte* mapped = nullptr;
		std::uint32_t capacity = 0;
		std::atomic<std::uint32_t>* cursor = nullptr;
	};

	/** @brief The pass a recording is in, which decides the pipeline a lane's bucket binds. */
	enum class RecordPass : std::uint8_t
	{
		Depth,         // the Z pipelines (IndirectState::zPipelines by zGroups): main depth, reflection's faces, first person's depth
		Colour,        // the plain colour pipelines (plainColour): main colour (EQUAL), the decals' second pass, forward
		DecalDepth,    // the opaque decals' depth pass (plainDepth)
		Shadow,        // a shadow view or occlusion map (ShadowIndirectState::pipelines)
		Refraction,    // the refraction normals (IndirectState::refraction)
		WaterMask,     // deferred range 0's pipelines (IndirectState::deferred or deferredAlternate), each with its stencil reference
		WaterSurface,  // deferred range 1's
		FocusMark,     // the focus marks (IndirectState::zMarkPipelines by zGroups), with the view's stencil reference
	};

	/** @brief The main draw of a draw family that the frame draws. */
	struct FamilyDraw
	{
		std::size_t family = 0;
		std::shared_ptr<const void> pipelines;
		RenderGraph::BufferRef row;
		rhi::ResourceHandle arguments{};
		rhi::ResourceHandle indices{};  // the family's own index buffer, or null
	};

	/** @brief What a site's recordings bind. Handles stay valid while `main` and `shadow` hold their set versions. */
	struct RecordBindings
	{
		rhi::DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		const IndirectState* main = nullptr;          // of the frame's or the revision's catalog
		const ShadowIndirectState* shadow = nullptr;  // shadow views only
		rhi::ResourceHandle indexPool{};              // R16, the whole buffer
		// Per geometry slot, its first index as of the frame's first drawing commit. kNoRange is not drawn.
		std::span<const std::uint32_t> poolFirsts;
		std::array<std::uint32_t, kFramePushWords> framePush{};
		// Addresses of a shadow view's latched blocks.
		std::array<std::uint32_t, kShadowPushWords> shadowPush{};
		// Per key slot, the ShadowIndirectState::pipelines index. Lookups::kNone skips the draws.
		std::span<const std::uint32_t> shadowMapRow;
		std::uint64_t lodFadeFrame = 0;
		// D3D12 pushes the ref instead, since no layout can turn the address into a view.
		RenderGraph::BufferRef lodFadeFrameRef;
		// Terrain Blending's depth offset, for a terrain group 1 twin's recording.
		bool offsetDepth = false;
		// Draw the deferred ranges' alternate programs (DeferredRangeContribution::alternate).
		bool alternatePrograms = false;
		// By object, for the forward draws' sort keys (BuildDrawsCS's StageForwardKey).
		std::span<const ForwardSortRow> sortRows;
		std::array<float, 16> viewProj{};
		std::span<const FamilyDraw> families;
	};

	/** @brief One recording's state. It adds its counts to the frame's when it goes. */
	struct RecordContext
	{
		rhi::CommandList& list;
		const ViewBatchSet& set;
		ViewType view = ViewType::Main;
		Site site = Site::Depth;
		bool depthPass = false;  // with view Decal, the decal depth pass
		const RecordBindings& bindings;
		FrameCounters& counters;
		// Batches draw their runs from this buffer, and direct draws use the pulled pipelines too. Null draws directly.
		const IndirectBuffer* indirect = nullptr;
		// First person's colour pass has only two targets, so its draws keep their view pipelines (VUID-vkCmdDrawIndexed-colorAttachmentCount-06179).
		bool mainTargets = true;

		RecordPass pass = RecordPass::Colour;
		rhi::PipelineLayoutHandle layout{};  // an indirect run's D3D12 signature is made for it
		std::uint32_t boundBucket = ~0u;
		rhi::PipelineHandle boundPipeline{};
		std::uint32_t stencilRef = ~0u;  // the water passes' last reference set
		// A focus mark view's stencil reference. Nonzero makes BeginList take the FocusMark pass.
		std::uint32_t markRef = 0;
		// Whether colour or depth draws use the keys' own pipelines under the main layout, and whether that layout is bound.
		bool pushedColour = false;
		bool mainLayoutBound = false;
		std::uint32_t drawn = 0;
		// sameBinds: binds of the pipeline already bound, for another bucket.
		std::uint32_t binds = 0, sameBinds = 0, pushes = 0, indirects = 0;
		std::uint64_t indices = 0;
		// Whether the last pushed draw words are a run's. A direct draw replaces them.
		bool runWordsPushed = false;

		~RecordContext();
	};

	RecordPass PassOf(ViewType a_view, bool a_depthPass);

	/** @brief Binds what the list's draws share, at the start of every list. False when the pass's state is not valid, and then nothing may be recorded. */
	bool BeginList(RecordContext& a_context);

	/**
	 * @brief Cull job. Writes a_batch's draws and runs into a_buffer and returns the indices written. The recorder draws lanes that do not
	 * fit directly. a_pass is the pass BeginList takes for the view.
	 */
	std::uint64_t WriteIndirectDraws(CulledBatch& a_batch, const ViewBatchSet& a_set, ViewType a_view, RecordPass a_pass, const RecordBindings& a_bindings, const IndirectBuffer& a_buffer, CullArena& a_arena);

	/** @brief Records a_batch's draws in lane order, without main colour's terrain group lanes and cull-only lanes. */
	void RecordBatch(RecordContext& a_context, const CulledBatch& a_batch);

	/** @brief A terrain group's colour draws in the second pass. */
	void RecordTerrainGroup(RecordContext& a_context, std::uint32_t a_group, std::span<const CulledBatch* const> a_batches);

	/** @brief A blended draw in SortForward's order. */
	struct StagedForwardDraw
	{
		std::uint32_t bucket = 0, sequence = 0, objectWord = 0;
	};

	/**
	 * @brief Any thread. The batches' lanes whose flags in a_laneBits equal a_lanes, in the engine's blended order, merged across batches. The
	 * block-out hosts (kLaneBlockOutHost) come first and the engine's grouped alphas (kLaneForwardLast) last. Within a kind: farther first,
	 * then a plain draw before a group's at equal depth, then by group, ordinal, object and first index. a_bindings' sort rows,
	 * view-projection and pool firsts must be final.
	 */
	std::vector<StagedForwardDraw> SortForward(const ViewBatchSet& a_set, const RecordBindings& a_bindings, std::span<const CulledBatch* const> a_batches,
		std::uint32_t a_laneBits, std::uint32_t a_lanes);

	void RecordForward(RecordContext& a_context, std::span<const StagedForwardDraw> a_draws);

	/** @brief One decal group's draws, in the decal list's order. */
	void RecordDecalGroup(RecordContext& a_context, std::uint32_t a_group, std::span<const CulledBatch* const> a_batches);

	/** @brief Draw families' instanced indirect draws in main depth or colour. Leaves their pipeline and push data bound, so a_context's list ends with them. */
	void RecordFamilyDraws(RecordContext& a_context, std::span<const FamilyDraw> a_draws);
}
