
#include "SceneRenderer/Render/Direct/Recorder.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <rhi.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace SceneRenderer::Direct
{
	namespace
	{
		// Pushed per draw. BeginList zeroes the rest once.
		constexpr std::uint32_t kDirectDrawWords = kDirectDrawPushFlags + 1;
		static_assert(kZDrawPushSequences == 0 && kShadowDrawPushSequences == 0 && kDirectDrawWords <= kDrawPushWords);

		void Split(std::uint32_t* a_words, std::uint64_t a_value)
		{
			a_words[0] = static_cast<std::uint32_t>(a_value);
			a_words[1] = static_cast<std::uint32_t>(a_value >> 32);
		}
		void Split(std::uint32_t* a_words, RenderGraph::BufferRef a_ref)
		{
			a_words[0] = a_ref.viewSlot;
			a_words[1] = a_ref.byteOffset;
		}

		/** @brief a_main: the main layout of a pushed colour list, whose draws push their whole range. */
		void BindListLayout(RecordContext& a_context, bool a_main)
		{
			const auto& bindings = a_context.bindings;
			auto& list = a_context.list;
			const bool shadowLayout = a_context.pass == RecordPass::Shadow || a_context.pass == RecordPass::Refraction;
			list.BindLayout(a_main ? bindings.main->layout : a_context.layout);
			if (shadowLayout)
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kShadowPushWords, bindings.shadowPush.data());
			else
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, bindings.framePush.data());
			a_context.mainLayoutBound = a_main;
			if (a_main)
				return;
			// Each draw then pushes only its first kDirectDrawWords.
			const std::uint32_t zeros[kDrawPushWords]{};
			list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, zeros);
			std::uint32_t bases[4]{};
			const auto& set = a_context.set;
			if (a_context.pass == RecordPass::Shadow) {
				Split(bases + 2, set.shadowRowsRef);
			} else {
				Split(bases, set.pipelineRowsRef);
				Split(bases + 2, set.materialRowsRef);
			}
			list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, kDirectDrawPushRowBases, 4, bases);
		}

		/** @brief a_values[a_index], or a_other past the end. */
		template <class Values>
		typename Values::value_type At(const Values& a_values, std::size_t a_index, typename Values::value_type a_other = {})
		{
			return a_index < a_values.size() ? a_values[a_index] : a_other;
		}

		/** @brief A main view's bucket's index in the pipeline catalog, ~0u for none. */
		std::uint32_t CatalogIndex(const RecordContext& a_context, std::uint32_t a_bucket)
		{
			return At(a_context.set.buckets[static_cast<std::size_t>(a_context.view)].pipeline, a_bucket, ~0u);
		}

		/** @brief The key's own pipeline under the main layout, null for the pulled one. */
		rhi::PipelineHandle PushedPipeline(const RecordContext& a_context, std::uint32_t a_bucket)
		{
			if (!a_context.pushedColour)
				return {};
			const auto& main = *a_context.bindings.main;
			return At(a_context.pass == RecordPass::Depth ? main.depth : main.colour, CatalogIndex(a_context, a_bucket));
		}

		/** @brief The pulled pipeline a bucket binds in a pass, null for none. */
		rhi::PipelineHandle PulledBucketPipeline(const ViewBatchSet& a_set, ViewType a_view, RecordPass a_pass, const RecordBindings& a_bindings, std::uint32_t a_bucket)
		{
			const auto* main = a_bindings.main;
			if (a_pass == RecordPass::Refraction)
				return a_bucket ? main->refractionLines : main->refraction;
			const auto& buckets = a_set.buckets[static_cast<std::size_t>(a_view)].pipeline;
			if (a_bucket >= buckets.size())
				return {};
			const std::uint32_t index = buckets[a_bucket];
			switch (a_pass) {
			case RecordPass::Depth:
				return At(main->zPipelines, At(main->zGroups, index, ~0u));
			case RecordPass::FocusMark:
				return At(main->zMarkPipelines, At(main->zGroups, index, ~0u));
			case RecordPass::Colour:
				return At(main->plainColour, index);
			case RecordPass::DecalDepth:
				return At(main->plainDepth, index);
			case RecordPass::WaterMask:
			case RecordPass::WaterSurface:
				return At((a_bindings.alternatePrograms ? main->deferredAlternate : main->deferred)[a_pass == RecordPass::WaterMask ? 0 : 1], index);
			case RecordPass::Shadow:
				// The bucket is a key slot, so its pipeline comes from the view's map row.
				return At(a_bindings.shadow->pipelines, At(a_bindings.shadowMapRow, index, ~0u));
			default:
				return {};
			}
		}

		/** @brief False when the bucket has no pipeline, and its draws are skipped. */
		bool BindBucket(RecordContext& a_context, std::uint32_t a_bucket)
		{
			if (a_bucket == a_context.boundBucket)
				return a_context.boundPipeline.valid();
			a_context.boundBucket = a_bucket;
			const rhi::PipelineHandle previous = a_context.boundPipeline;
			const rhi::PipelineHandle pushed = PushedPipeline(a_context, a_bucket);
			a_context.boundPipeline = pushed.valid() ? pushed :
			                                           PulledBucketPipeline(a_context.set, a_context.view, a_context.pass, a_context.bindings, a_bucket);
			if (a_context.boundPipeline.valid()) {
				if (pushed.valid() != a_context.mainLayoutBound)
					BindListLayout(a_context, pushed.valid());
				a_context.list.BindPipeline(a_context.boundPipeline);
				++a_context.binds;
				if (previous == a_context.boundPipeline)
					++a_context.sameBinds;
				// The water type's bit for the mask, the surface's test value.
				if (a_context.pass == RecordPass::WaterMask || a_context.pass == RecordPass::WaterSurface) {
					const auto& stencil = a_context.bindings.main->deferredStencil[a_context.pass == RecordPass::WaterMask ? 0 : 1];
					const std::uint32_t reference = At(stencil, CatalogIndex(a_context, a_bucket));
					if (reference != a_context.stencilRef) {
						a_context.stencilRef = reference;
						a_context.list.SetStencilRef(reference);
					}
				}
			}
			return a_context.boundPipeline.valid();
		}

		/** @brief Whether a pass's draws bind their rows. Only pipelines with Lighting's colour pixel stage read them. */
		bool BindsRows(RecordPass a_pass)
		{
			return ::RenderGraph::Backend::BoundDrawRows() && (a_pass == RecordPass::Colour || a_pass == RecordPass::DecalDepth);
		}

		/** @brief A main draw's pipeline row and material row addresses, from its packed rows (DrawArgs::rows). */
		std::array<std::uint64_t, 2> RowAddresses(const ViewBatchSet& a_set, std::uint32_t a_rows)
		{
			return { a_set.pipelineRowsBase + std::uint64_t(a_rows >> Draws::kRowPipelineShift) * kPipelineRowBytes,
				a_set.materialRowsBase + std::uint64_t(a_rows & Draws::kRowMaterialMask) * kMaterialRowBytes };
		}

		/** @brief A sequence's arguments and its first index in the pool's buffer. */
		struct PoolDraw
		{
			const DrawArgs* args = nullptr;  // null when it draws nothing this frame
			std::uint32_t firstIndex = 0;
		};
		PoolDraw PoolDrawOf(const ViewBatchSet& a_set, const RecordBindings& a_bindings, std::uint32_t a_sequence)
		{
			const DrawArgs* args = a_set.Args(a_sequence);
			if (!args || !args->indexCount)
				return {};
			const std::uint32_t poolFirst = At(a_bindings.poolFirsts, args->geometrySlot, Draws::IndexPool::kNoRange);
			return poolFirst == Draws::IndexPool::kNoRange ? PoolDraw{} : PoolDraw{ args, poolFirst + args->firstIndex };
		}

		/** @brief Pushes the same words as the GPU path's plain draws. */
		bool DrawSequenceDirect(RecordContext& a_context, std::uint32_t a_sequence, std::uint32_t a_objectWord)
		{
			const auto& set = a_context.set;
			const auto& bindings = a_context.bindings;
			const auto [args, firstIndex] = PoolDrawOf(set, bindings, a_sequence);
			if (!args)
				return false;
			auto& list = a_context.list;
			const auto draw = [&] {
				++a_context.pushes;
				a_context.indices += args->indexCount;
				list.DrawIndexed(args->indexCount, 1, firstIndex, 0, 0);
				return true;
			};
			if (a_context.mainLayoutBound) {
				// The sequence's push words, with rows placed at the set's bases.
				const DrawSequence* source = set.Sequence(a_sequence);
				if (!source)
					return false;
				DrawSequence s = *source;
				const auto rows = RowAddresses(set, args->rows);
				s.pipelineRowAddress = rows[0];
				s.materialRowAddress = rows[1];
				s.objectIndex = a_objectWord;
				SetSequenceBlocks(s);
				std::uint32_t pushed[kDrawPushArgumentWords];
				std::memcpy(pushed, reinterpret_cast<const std::byte*>(&s) + 4, sizeof(pushed));
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushArgumentWords, pushed);
				return draw();
			}
			// A D3D12 run's signature left its last instance in the instance word.
			if (std::exchange(a_context.runWordsPushed, false) && a_context.indirect && !a_context.indirect->layoutSignatures.empty()) {
				const std::uint32_t zero = 0;
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, kDrawPushInstance, 1, &zero);
			}
			std::uint32_t words[kDirectDrawWords]{};
			Split(words + kZDrawPushSequences, set.sequencesRef + std::uint64_t(a_sequence) * sizeof(DrawSequence));
			switch (a_context.pass) {
			case RecordPass::Shadow:
				break;
			case RecordPass::Refraction:
				if (bindings.lodFadeFrameRef)
					Split(words + kShadowDrawPushMaterialRows, bindings.lodFadeFrameRef);
				else
					Split(words + kShadowDrawPushMaterialRows, bindings.lodFadeFrame);
				break;
			default:
				words[kZDrawPushOffsetDepth] = bindings.offsetDepth ? 1u : 0u;
				break;
			}
			words[kDirectDrawPushObjectWord] = a_objectWord;
			words[kDirectDrawPushFlags] = kDirectFlagObjectWord | kDirectFlagRelativeRows;
			list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDirectDrawWords, words);
			if (BindsRows(a_context.pass)) {
				const auto rows = RowAddresses(set, args->rows);
				std::uint32_t bound[kDrawPushBoundRowWords];
				Split(bound, rows[0]);
				Split(bound + 2, rows[1]);
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, kDrawPushBoundRows, kDrawPushBoundRowWords, bound);
			}
			return draw();
		}

		// In the object word.
		constexpr std::uint32_t kCrossfadeCopyBit = 1u << 30;

		/** @brief Whether a lane's sequence is drawn under a_mask. Sequences past the mask's 16 are drawn only when all are, never as the copy. */
		bool SequenceDrawn(std::uint32_t a_mask, std::uint32_t a_sequence, std::uint32_t a_objectWord, std::uint32_t& a_word)
		{
			a_word = a_objectWord;
			if (a_sequence >= 16)
				return (a_mask & kDrawAllSequences) == kDrawAllSequences;
			if (!((a_mask >> a_sequence) & 1u))
				return false;
			if ((a_mask >> (16 + a_sequence)) & 1u)
				a_word |= kCrossfadeCopyBit;
			return true;
		}

		void DrawLane(RecordContext& a_context, const ViewBatch& a_batch, std::uint32_t a_lane, std::uint32_t a_objectWord, std::uint32_t a_mask)
		{
			const std::uint32_t count = a_batch.sequenceCount[a_lane];
			if (!count || !BindBucket(a_context, a_batch.pipelineBucket[a_lane]))
				return;
			const std::uint32_t first = a_batch.sequence[a_lane];
			for (std::uint32_t s = 0; s < count; ++s) {
				std::uint32_t word = 0;
				if (SequenceDrawn(a_mask, s, a_objectWord, word))
					a_context.drawn += DrawSequenceDirect(a_context, first + s, word) ? 1u : 0u;
			}
		}

		constexpr std::uint32_t kTerrainLanes = kLaneTerrainGroup1 | kLaneTerrainGroup2;

		/** @brief A blended draw and its place in the engine's order. */
		struct ForwardDraw
		{
			// 0: the block-out hosts (kLaneBlockOutHost). 2: the engine's grouped alphas (kLaneForwardLast).
			std::uint32_t phase = 1;
			float depth = 0.0f;
			std::uint32_t group = 0;
			std::uint32_t ordinal = 0;  // 0 for a plain draw
			std::uint32_t object = 0;
			std::uint32_t first = 0;
			std::uint32_t sequence = 0;
			std::uint32_t bucket = 0;
			std::uint32_t objectWord = 0;
		};

		// The engine sorts the blended list by view distance, farthest first (AE 106585, AE 107494, stable), and merges in ordered node groups by
		// their node's distance (AE 107675). A group draws whole in child order, before a nearer list pass and after one at its distance or
		// farther (AE 107673).
		bool Before(const ForwardDraw& a, const ForwardDraw& b)
		{
			if (a.phase != b.phase)
				return a.phase < b.phase;
			if (a.depth != b.depth)
				return a.depth > b.depth;
			if ((a.ordinal == 0) != (b.ordinal == 0))
				return a.ordinal == 0;
			if (a.group != b.group)
				return a.group < b.group;
			if (a.ordinal != b.ordinal)
				return a.ordinal < b.ordinal;
			if (a.object != b.object)
				return a.object < b.object;
			return a.first < b.first;
		}

		rhi::CommandSignatureHandle SignatureFor(const IndirectBuffer& a_buffer, rhi::PipelineLayoutHandle a_layout)
		{
			if (a_buffer.layoutSignatures.empty())
				return a_buffer.signature;
			for (const auto& entry : a_buffer.layoutSignatures)
				if (entry.layout == a_layout)
					return entry.signature->GetHandle();
			::RenderGraph::Fatal("Drawcall Limit Fix", "an indirect recording binds a layout with no draw signature");
		}

		/** @brief A batch's indirect draws for one part. */
		void RecordRuns(RecordContext& a_context, const CulledBatch& a_batch, std::uint32_t a_part)
		{
			const IndirectBuffer& buffer = *a_context.indirect;
			const bool rows = BindsRows(a_context.pass);
			const rhi::CommandSignatureHandle signature = rows ? buffer.rowsSignature : SignatureFor(buffer, a_context.layout);
			if (!signature.valid())
				::RenderGraph::Fatal("Drawcall Limit Fix", "a batch has indirect runs and its pass has no draw signature");
			const std::span<const IndirectRun> runs(a_batch.runs + a_batch.runStart[a_part], a_batch.runStart[a_part + 1] - a_batch.runStart[a_part]);
			const org::services::IndirectRunSource source{ .signature = signature, .buffer = buffer.buffer, .stride = IndirectDrawStride(), .argumentsOffset = rows ? 0u : buffer.argumentsOffset };
			org::services::IndirectRunState state{ .bound = a_context.boundPipeline, .wordsPushed = a_context.runWordsPushed, .binds = a_context.binds, .pushes = a_context.pushes, .indirects = a_context.indirects };
			a_context.drawn += org::services::RecordIndirectRuns(a_context.list, runs, source, state, [&a_context](rhi::CommandList& a_list, const IndirectRun&) {
				std::uint32_t words[kDirectDrawWords]{};
				Split(words + kZDrawPushSequences, a_context.set.sequencesRef);
				if (a_context.pass != RecordPass::Shadow)
					words[kZDrawPushOffsetDepth] = a_context.bindings.offsetDepth ? 1u : 0u;
				words[kDirectDrawPushFlags] = kDirectFlagDrawRecords | kDirectFlagRelativeRows;
				a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDirectDrawWords, words);
			});
			a_context.boundPipeline = state.bound;
			a_context.runWordsPushed = state.wordsPushed;
			a_context.binds = state.binds;
			a_context.pushes = state.pushes;
			a_context.indirects = state.indirects;
			// Forces a later direct draw to bind its bucket again.
			if (!runs.empty())
				a_context.boundBucket = ~0u;
		}
	}

	RecordContext::~RecordContext()
	{
		const auto add = []<class T>(T& a_counter, T a_value) {
			if (a_value)  // parallel recordings share the counters
				std::atomic_ref<T>(a_counter).fetch_add(a_value, std::memory_order_relaxed);
		};
		add(counters.drawn[static_cast<std::size_t>(view)], drawn);
		add(counters.binds, binds);
		add(counters.sameBinds, sameBinds);
		add(counters.pushes, pushes);
		add(counters.indirects, indirects);
		add(counters.indices[static_cast<std::size_t>(site)], indices);
		add(counters.viewIndices[static_cast<std::size_t>(view)], indices);
	}

	RecordPass PassOf(ViewType a_view, bool a_depthPass)
	{
		if (IsViewSetType(a_view))
			return a_depthPass ? RecordPass::Depth : RecordPass::Colour;
		switch (a_view) {
		case ViewType::Main:
			return a_depthPass ? RecordPass::Depth : RecordPass::Colour;
		case ViewType::Decal:
			return a_depthPass ? RecordPass::DecalDepth : RecordPass::Colour;
		case ViewType::Forward:
			return RecordPass::Colour;
		case ViewType::Refraction:
			return RecordPass::Refraction;
		case ViewType::Water:
			return a_depthPass ? RecordPass::WaterMask : RecordPass::WaterSurface;
		default:
			return RecordPass::Shadow;
		}
	}

	bool BeginList(RecordContext& a_context)
	{
		a_context.pass = a_context.markRef ? RecordPass::FocusMark : PassOf(a_context.view, a_context.depthPass);
		a_context.boundBucket = ~0u;
		a_context.boundPipeline = {};
		a_context.stencilRef = ~0u;
		const auto& bindings = a_context.bindings;
		if (a_context.pass == RecordPass::Shadow ? !bindings.shadow || !bindings.shadow->valid : !bindings.main || !bindings.main->valid)
			return false;
		a_context.layout = a_context.pass == RecordPass::Shadow     ? bindings.shadow->layout :
		                   a_context.pass == RecordPass::Refraction ? bindings.main->refractionLayout :
		                                                              bindings.main->zLayout;
		if (!a_context.layout.valid() || (a_context.pass == RecordPass::Refraction && !bindings.main->refraction.valid()))
			return false;
		auto& list = a_context.list;
		list.SetDescriptorHeaps(bindings.resourceHeap, bindings.samplerHeap);
		list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
		// Pushed pipelines are built for the main pass's formats, so a set that draws into its own target keeps its view pipelines
		// (VUID-vkCmdDrawIndexed-dynamicRenderingUnusedAttachments-08911). D3D12 builds no unpulled pipelines.
		a_context.pushedColour = !a_context.indirect && !::RenderGraph::Backend::IsD3D12() && bindings.main && bindings.main->layout.valid() &&
		                         ((a_context.pass == RecordPass::Colour && !DrawsOwnTarget(a_context.view) && a_context.mainTargets &&
									  !bindings.main->colour.empty()) ||
									 (a_context.pass == RecordPass::Depth && !bindings.offsetDepth && !bindings.main->depth.empty()));
		BindListLayout(a_context, false);
		a_context.runWordsPushed = false;
		if (a_context.indirect) {
			std::uint32_t records[2]{};
			Split(records, a_context.indirect->ref);
			list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, kDirectDrawPushDrawRecords, 2, records);
		}
		list.SetIndexBuffer(rhi::IndexBufferView{ bindings.indexPool, 0, 0, rhi::Format::R16_UInt });
		if (a_context.pass == RecordPass::FocusMark) {
			a_context.stencilRef = a_context.markRef;
			list.SetStencilRef(a_context.markRef);
		}
		return true;
	}

	std::uint64_t WriteIndirectDraws(CulledBatch& a_batch, const ViewBatchSet& a_set, ViewType a_view, RecordPass a_pass, const RecordBindings& a_bindings, const IndirectBuffer& a_buffer, CullArena& a_arena)
	{
		std::uint64_t indices = 0;
		const ViewBatch& batch = *a_batch.batch;
		// Main colour draws the terrain groups apart, in the second pass.
		const bool parts = a_view == ViewType::Main && a_pass == RecordPass::Colour;
		const auto partOf = [&](std::uint32_t a_lane) -> std::uint32_t {
			if (!parts)
				return 0u;
			const std::uint32_t flags = batch.flags[a_lane];
			return (flags & kLaneTerrainGroup1) ? 1u : (flags & kLaneTerrainGroup2) ? 2u :
			                                                                          0u;
		};
		org::services::IndirectRunCounts<3> counts;
		for (std::uint32_t k = 0; k < a_batch.count; ++k) {
			const std::uint32_t lane = a_batch.lanes[k];
			const std::uint32_t drawn = a_batch.drawMasks[k] & kDrawAllSequences;
			if (const std::uint32_t count = batch.sequenceCount[lane])
				counts.Lane(partOf(lane), batch.pipelineBucket[lane], drawn == kDrawAllSequences ? count : static_cast<std::uint32_t>(std::popcount(drawn)));
		}
		const auto first = org::services::ReserveIndirectDraws(*a_buffer.cursor, a_buffer.capacity, counts.Draws());
		if (!first)
			return indices;
		auto* runs = a_arena.Make<IndirectRun>(counts.Runs());
		org::services::IndirectRunWriter<3> writer(counts, *first, runs);
		const auto bind = [&](std::uint32_t a_bucket) {
			org::services::IndirectRunBinding binding;
			binding.pipeline = PulledBucketPipeline(a_set, a_view, a_pass, a_bindings, a_bucket);
			return binding;
		};
		std::byte* const mapped = a_buffer.mapped;
		const std::uint32_t prefix = IndirectDrawPrefix(), stride = IndirectDrawStride();
		const bool rows = BindsRows(a_pass);
		for (std::uint32_t k = 0; k < a_batch.count; ++k) {
			const std::uint32_t lane = a_batch.lanes[k];
			const std::uint32_t mask = a_batch.drawMasks[k], count = batch.sequenceCount[lane], part = partOf(lane);
			if (!count || !writer.Bucket(part, batch.pipelineBucket[lane], bind))
				continue;
			const std::uint32_t objectWord = a_batch.objectWords[k];
			const std::uint32_t sequence = batch.sequence[lane];
			for (std::uint32_t s = 0; s < count; ++s) {
				std::uint32_t word = 0;
				if (!SequenceDrawn(mask, s, objectWord, word))
					continue;
				const auto [args, firstIndex] = PoolDrawOf(a_set, a_bindings, sequence + s);
				if (!args)
					continue;
				const std::uint32_t at = writer.Append(part);
				// Write-combined memory, so write in order and never read. The prefix word is the draw's instance or its rows.
				std::byte* const record = mapped + std::uint64_t(at) * stride;
				if (rows) {
					const auto addresses = RowAddresses(a_set, args->rows);
					std::memcpy(record, addresses.data(), sizeof(addresses));
				} else {
					std::memcpy(record + prefix - sizeof(at), &at, sizeof(at));
				}
				IndirectDraw& draw = *reinterpret_cast<IndirectDraw*>(record + prefix);
				draw.indexCount = args->indexCount;
				indices += args->indexCount;
				draw.instanceCount = 1;
				draw.firstIndex = firstIndex;
				draw.vertexOffset = 0;
				draw.firstInstance = at;
				draw.sequence = sequence + s;
				draw.objectWord = word;
			}
		}
		writer.Finish(a_batch.runStart);
		a_batch.runs = runs;
		return indices;
	}

	void RecordBatch(RecordContext& a_context, const CulledBatch& a_batch)
	{
		if (a_batch.runs) {
			RecordRuns(a_context, a_batch, 0);
			return;
		}
		const ViewBatch& batch = *a_batch.batch;
		const bool skipTerrain = a_context.view == ViewType::Main && a_context.pass == RecordPass::Colour;
		for (std::uint32_t k = 0; k < a_batch.count; ++k) {
			const std::uint32_t lane = a_batch.lanes[k];
			if (!skipTerrain || !(batch.flags[lane] & kTerrainLanes))
				DrawLane(a_context, batch, lane, a_batch.objectWords[k], a_batch.drawMasks[k]);
		}
	}

	void RecordTerrainGroup(RecordContext& a_context, std::uint32_t a_group, std::span<const CulledBatch* const> a_batches)
	{
		const std::uint32_t flag = a_group == 1 ? kLaneTerrainGroup1 : kLaneTerrainGroup2;
		for (const CulledBatch* culled : a_batches) {
			if (culled->runs) {
				RecordRuns(a_context, *culled, a_group);
				continue;
			}
			const ViewBatch& batch = *culled->batch;
			for (std::uint32_t k = 0; k < culled->count; ++k) {
				const std::uint32_t lane = culled->lanes[k];
				if (batch.flags[lane] & flag)
					DrawLane(a_context, batch, lane, culled->objectWords[k], culled->drawMasks[k]);
			}
		}
	}

	ForwardSortRow ForwardSortRowOf(const BindlessPlacement& a_row)
	{
		ForwardSortRow row;
		std::memcpy(row.forwardSort, a_row.forwardSort, sizeof(row.forwardSort));
		std::memcpy(row.bound, a_row.bound, sizeof(row.bound));
		return row;
	}

	std::vector<StagedForwardDraw> SortForward(const ViewBatchSet& a_set, const RecordBindings& a_bindings, std::span<const CulledBatch* const> a_batches,
		std::uint32_t a_laneBits, std::uint32_t a_lanes)
	{
		const auto& m = a_bindings.viewProj;
		// Reused, grown to the largest forward list.
		thread_local std::vector<ForwardDraw> draws;
		draws.clear();
		for (const CulledBatch* culled : a_batches) {
			const ViewBatch& batch = *culled->batch;
			for (std::uint32_t k = 0; k < culled->count; ++k) {
				const std::uint32_t lane = culled->lanes[k];
				const std::uint32_t flags = batch.flags[lane];
				if ((flags & a_laneBits) != a_lanes)
					continue;
				const std::uint32_t object = batch.object[lane];
				// A BSOrderedNode group's leaf sorts at its node's centre.
				ForwardDraw draw{};
				draw.object = object;
				// The refraction pass has two pipelines, whatever the list's buckets are.
				draw.bucket = !(flags & kLaneRefraction) ? batch.pipelineBucket[lane] : (flags & kLaneRefractionLines) ? 1u :
				                                                                                                         0u;
				draw.phase = (flags & kLaneBlockOutHost) ? 0u : (flags & kLaneForwardLast) ? 2u :
				                                                                             1u;
				const std::uint32_t laneWord = culled->objectWords[k];
				const std::uint32_t mask = culled->drawMasks[k];
				if (object < a_bindings.sortRows.size()) {
					const ForwardSortRow& placement = a_bindings.sortRows[object];
					draw.ordinal = std::bit_cast<std::uint32_t>(placement.forwardSort[3]);
					const float* centre = draw.ordinal != 0 ? placement.forwardSort : placement.bound;
					const float clipW = m[12] * centre[0] + m[13] * centre[1] + m[14] * centre[2] + m[15];
					draw.depth = std::isnan(clipW) ? 0.0f : clipW;  // a NaN would break the order
					if (draw.ordinal != 0)
						draw.group = (std::bit_cast<std::uint32_t>(centre[0]) * 0x9E3779B1u) ^ (std::bit_cast<std::uint32_t>(centre[1]) * 0x85EBCA77u) ^
						             (std::bit_cast<std::uint32_t>(centre[2]) * 0xC2B2AE3Du);
				}
				for (std::uint32_t s = 0; s < batch.sequenceCount[lane]; ++s) {
					if (!SequenceDrawn(mask, s, laneWord, draw.objectWord))
						continue;
					draw.sequence = batch.sequence[lane] + s;
					const auto [args, firstIndex] = PoolDrawOf(a_set, a_bindings, draw.sequence);
					if (!args)
						continue;
					draw.first = firstIndex;
					draws.push_back(draw);
				}
			}
		}
		std::sort(draws.begin(), draws.end(), Before);
		std::vector<StagedForwardDraw> sorted(draws.size());
		for (std::size_t i = 0; i < draws.size(); ++i)
			sorted[i] = { draws[i].bucket, draws[i].sequence, draws[i].objectWord };
		return sorted;
	}

	void RecordForward(RecordContext& a_context, std::span<const StagedForwardDraw> a_draws)
	{
		for (const auto& draw : a_draws)
			if (BindBucket(a_context, draw.bucket))
				a_context.drawn += DrawSequenceDirect(a_context, draw.sequence, draw.objectWord) ? 1u : 0u;
	}

	void RecordDecalGroup(RecordContext& a_context, std::uint32_t a_group, std::span<const CulledBatch* const> a_batches)
	{
		const auto& set = a_context.set;
		if (std::size_t(a_group) + 1 >= set.decalGroupFirst.size())
			return;
		const std::uint64_t from = set.decalGroupFirst[a_group], to = set.decalGroupFirst[a_group + 1];
		if (from >= to)
			return;
		for (const CulledBatch* culled : a_batches) {
			const ViewBatch& batch = *culled->batch;
			const std::uint64_t base = std::uint64_t(batch.index) * kBatchLanes;
			if (base >= to || base + batch.count <= from)
				continue;
			for (std::uint32_t k = 0; k < culled->count; ++k) {
				const std::uint32_t lane = culled->lanes[k];
				if (base + lane >= from && base + lane < to)
					DrawLane(a_context, batch, lane, culled->objectWords[k], culled->drawMasks[k]);
			}
		}
	}

	void RecordFamilyDraws(RecordContext& a_context, std::span<const FamilyDraw> a_draws)
	{
		const auto& bindings = a_context.bindings;
		const bool colour = a_context.pass == RecordPass::Colour;
		auto& list = a_context.list;
		for (const FamilyDraw& draw : a_draws) {
			if (colour) {
				list.BindLayout(bindings.main->zLayout);
				list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, bindings.framePush.data());
			}
			// The CPU pipeline has no HZB, so the depth draw is phase 1's.
			Extensions::DrawFamilies()[draw.family].main.record(
				{ list, colour ? Api::DrawFamilyPass::Colour : Api::DrawFamilyPass::Depth, draw.pipelines, draw.row, draw.arguments, {}, {}, draw.indices });
			if (draw.indices.valid())
				list.SetIndexBuffer(rhi::IndexBufferView{ bindings.indexPool, 0, 0, rhi::Format::R16_UInt });
		}
		// So a site that drew only families still counts as drawing.
		a_context.drawn += static_cast<std::uint32_t>(a_draws.size());
	}
}
