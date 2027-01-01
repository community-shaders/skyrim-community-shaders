#pragma once

// Recording helpers for the draw passes, and the common passes of a feature's epoch: latched copies and the
// shadow index pool copies. Self-contained, since feature passes include it.

#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Payload/Latched.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include <ORGModuleServices/Passes/BucketPlan.h>
#include <ORGModuleServices/Passes/BucketedDraws.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <RenderPasses/LatchedCopiesPass.h>
#include <rhi.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::Draws
{
	struct GraphConditions;

	/** @brief A declared buffer's view ref at recording, null without a graph host device. The pass must declare it for the shader read too. */
	RenderGraph::BufferRef RecordingBufferRef(const org::RecordingContext& a_recording, const org::ResourceBindingToken& a_binding);

	struct ShadowResources;

	/** @brief The shape (owner) and its lists. A host epoch adds one group per hosted view, in its order. copyFixed false leaves out the zeroed count lists. */
	using LatchedSource = org::LatchedSource;
	/**
	 * @brief An epoch's first pass, which copies its latched values, and its hosted shapes', to where its passes read them. A copy to a
	 * target a_targets() did not declare is skipped.
	 */
	std::shared_ptr<org::RenderPass> MakeLatchedCopiesPass(const GraphConditions& a_conditions, std::function<std::vector<LatchedTarget>()> a_targets,
		std::function<LatchedSource(const org::PassPrepareContext&)> a_source, std::atomic<std::shared_ptr<const std::vector<const void*>>>* a_declared = nullptr);

	/** @brief The shadow epoch's index pool copies, dispatched from the shadow shape's latch. */
	std::shared_ptr<org::RenderPass> MakeShadowIndexPoolPass(const std::shared_ptr<ShadowResources>& a_resources);

	/** @brief The main commit that wrote the frame record a pass draws with, which decides what it binds from t16 up. */
	enum class FrameRecordKind : std::uint8_t
	{
		Depth,   // the depth commit: the Z-prepass phases
		Colour,  // the colour commit: colour, water, forward and first person
	};

	/**
	 * @brief Declares what draws read through a frame record: its own buffers and the payload, and for a colour record its frame buffers
	 * (t16 and up), Light Limit Fix's lights (t35-t37) and the frame textures' ids.
	 */
	void DeclareFrameBuffers(org::PassBuilder& a_builder, const Resources& a_resources, FrameRecordKind a_kind = FrameRecordKind::Colour);

	/** @brief Declares the late-bound buffers of the installed payload's parts. DeclareFrameBuffers does this too. */
	void DeclarePayloadReads(org::PassBuilder& a_builder);

	/** @brief D3D12 below Shader Model 6.8 starts one word earlier: the instance word the signature writes into kDrawPushInstance. */
	inline std::uint64_t PlainDrawArgumentsOffset() { return ::RenderGraph::Backend::D3D12InstanceWord() ? kSequenceDrawOffset - 4 : kSequenceDrawOffset; }

	/** @brief A plain draw's signature and where its arguments start in a sequence. */
	struct PlainDraws
	{
		rhi::CommandSignatureHandle signature{};
		std::uint64_t argumentsOffset = 0;
	};
	/** @brief For the Z-prepass and the deferred ranges, whose stages read their rows by the draw's instance. */
	inline PlainDraws PlainDepthDraws(const IndirectState& a_state) { return { a_state.zDrawSignature, PlainDrawArgumentsOffset() }; }
	/** @brief For the plain colour and decal depth pipelines, which bind their rows where Backend::BoundDrawRows says so. */
	inline PlainDraws PlainColourDraws(const IndirectState& a_state)
	{
		return { a_state.colourDrawSignature, ::RenderGraph::Backend::BoundDrawRows() ? kSequenceBoundRowsOffset : PlainDrawArgumentsOffset() };
	}

	/** @brief The push words of a plain bucket draw whose records start at a_first of the sequences. */
	inline void PushBucketDrawWords(rhi::CommandList& a_commands, RenderGraph::BufferRef a_sequencesRef, std::uint64_t a_first, bool a_offsetDepth = false)
	{
		std::uint32_t words[kDrawPushWords]{};
		const RenderGraph::BufferRef sequence = a_sequencesRef + a_first * sizeof(DrawSequence);
		words[kZDrawPushSequences] = sequence.viewSlot;
		words[kZDrawPushSequences + 1] = sequence.byteOffset;
		words[kZDrawPushOffsetDepth] = a_offsetDepth ? 1u : 0u;
		a_commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
	}

	/** @brief a_countWordBase is the first bucket's word. */
	inline org::services::BucketedDrawSource PlainBucketSource(const PlainDraws& a_draws, rhi::ResourceHandle a_sequences, rhi::ResourceHandle a_counts,
		std::uint64_t a_countWordBase = 0)
	{
		return { a_draws.signature, a_sequences, sizeof(DrawSequence), a_draws.argumentsOffset, a_counts, a_countWordBase };
	}

	/** @brief One counted draw: a_capacity sequences from a_first, counted by word a_bucket of a_counts. */
	inline void RecordBucketDraw(rhi::CommandList& a_commands, const PlainDraws& a_draws, rhi::ResourceHandle a_sequences, RenderGraph::BufferRef a_sequencesRef,
		std::uint64_t a_first, rhi::PipelineHandle a_pipeline, rhi::ResourceHandle a_counts, std::uint32_t a_bucket, std::uint32_t a_capacity, bool a_offsetDepth = false)
	{
		const org::services::BucketRange bucket{ 0, a_capacity };
		org::services::RecordBuckets(a_commands, PlainBucketSource(a_draws, a_sequences, a_counts, a_bucket), a_first, std::span(&bucket, 1),
			[&](rhi::CommandList& a_list, const org::services::BucketRange&, std::uint64_t a_record) {
				a_list.BindPipeline(a_pipeline);
				PushBucketDrawWords(a_list, a_sequencesRef, a_record, a_offsetDepth);
				return true;
			});
	}

	/** @brief Colour attachments, loaded and stored. */
	template <std::size_t N>
	std::array<rhi::ColorAttachment, N> LoadedColours(org::PassRecordContext& a_recording, const std::array<org::DeclaredViewToken, N>& a_tokens, std::uint32_t a_count)
	{
		std::array<rhi::ColorAttachment, N> out{};
		for (std::uint32_t i = 0; i < a_count; ++i)
			out[i] = { .rtv = a_recording.View(a_tokens[i]), .resource = a_recording.Resolve(a_tokens[i].Resource()).GetHandle() };
		return out;
	}
	/** @brief The depth attachment, depth and stencil loaded and stored. */
	inline rhi::DepthAttachment LoadedDepth(org::PassRecordContext& a_recording, const org::DeclaredViewToken& a_view)
	{
		return { .dsv = a_recording.View(a_view), .stencilLoad = rhi::LoadOp::Load, .stencilStore = rhi::StoreOp::Store };
	}
}
