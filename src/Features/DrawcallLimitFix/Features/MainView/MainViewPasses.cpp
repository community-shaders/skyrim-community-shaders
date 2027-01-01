// The main opaque pass: DCLF's draws in both phases of the Z-prepass and in the main colour pass.

#include "Features/DrawcallLimitFix/Features/MainView/MainView.h"
#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Epochs.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>
#include <rhi_interop_vulkan.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace SceneRenderer::Draws
{
	namespace
	{
		/** @brief What MainOpaquePass::Record's stages share. */
		struct MainRecording
		{
			const PassBindings& bindings;
			const PreparedDraws& prepared;
			org::PassRecordContext& recording;
			const PassFrame& frame;
			rhi::CommandList& commands;
			rhi::ResourceHandle sequences;
			const rhi::PassBeginInfo& begin;  // depth attached, no colours
			const rhi::DepthAttachment& depth;

			void BindFrame() const
			{
				commands.BindLayout(frame.indirect.zLayout);
				PushFrameWords(commands, prepared.framePushWords, prepared.frameTextures.get(), recording.Run());
			}
			void BindPool() const
			{
				commands.SetIndexBuffer(rhi::IndexBufferView{ recording.Resolve(bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt });
			}
			void BeginDraws(const rhi::PassBeginInfo& a_begin) const
			{
				commands.BeginPass(a_begin);
				commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
				BindFrame();
			}
			void DrawFamily(std::size_t a_family, Api::DrawFamilyPass a_pass) const
			{
				const auto& drawn = prepared.families[a_family];
				const auto& indices = bindings.familyIndices[a_family];
				Extensions::DrawFamilies()[a_family].main.record({ commands, a_pass, drawn.drawn, drawn.row,
					recording.Resolve(bindings.familyArguments[a_family]).GetHandle(), {}, {},
					indices.globalResourceID ? recording.Resolve(indices).GetHandle() : rhi::ResourceHandle{} });
				// The pass's later draws read the index pool.
				if (indices.globalResourceID && bindings.pool.globalResourceID)
					BindPool();
			}
			/** @brief The drawn families that write IDs (a_ids) or those that do not. */
			void DrawFamilies(bool a_ids, Api::DrawFamilyPass a_pass) const
			{
				for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
					if (prepared.families[f].drawn && Extensions::Resolves(f) == a_ids)
						DrawFamily(f, a_pass);
			}
		};

		/**
		 * @brief The Z-prepass draws, one plain indexed indirect draw per bucket.
		 * A plain draw cannot bind its own vertex buffer or push data, so the vertex stage fetches through its sequence (Lighting.hlsl).
		 */
		void RecordDepthDraws(const MainRecording& a_pass)
		{
			const auto& frame = a_pass.frame;
			auto& commands = a_pass.commands;
			a_pass.BeginDraws(a_pass.begin);
			a_pass.BindPool();
			const auto counts = a_pass.recording.Resolve(a_pass.bindings.bucketCounts).GetHandle();
			const RenderGraph::BufferRef sequencesRef = SceneRenderer::Draws::RecordingBufferRef(a_pass.recording, a_pass.bindings.sequences);
			const std::uint64_t phaseBase = a_pass.prepared.phaseTwo ? std::uint64_t(frame.sequenceDraws) : 0;
			auto drawCall = [&](const PassFrame::ZCall& a_call, rhi::PipelineHandle a_pipeline, bool a_offsetDepth) {
				RecordBucketDraw(commands, PlainDepthDraws(frame.indirect), a_pass.sequences, sequencesRef, phaseBase + a_call.first, a_pipeline, counts, a_call.bucket,
					a_call.capacity, a_offsetDepth);
			};
			// Near terrain twins draw with Terrain Blending's depth offset, as its depth hook does (OFFSET_DEPTH).
			bool terrainNear = false;
			const auto writesIds = [&](const PassFrame::ZCall& a_call) { return a_pass.prepared.ids && a_call.foliageIds.valid(); };
			for (const auto& call : frame.zPlan->calls) {
				if (writesIds(call))
					continue;
				drawCall(call, call.pipeline, call.terrainNear);
				terrainNear = terrainNear || call.terrainNear;
			}
			const auto familyPass = a_pass.prepared.phaseTwo ? Api::DrawFamilyPass::DepthPhaseTwo : Api::DrawFamilyPass::Depth;
			a_pass.DrawFamilies(false, familyPass);
			commands.EndPass();
			// The draws that write IDs go after the buckets, which hide part of them: foliage, then the families. The other draws attach no
			// colour target, which keeps their depth-only rate. Phase one's pass starts the frame's IDs, so it runs without a draw too.
			if (a_pass.prepared.ids) {
				rhi::ColorAttachment ids{};
				ids.rtv = a_pass.recording.View(a_pass.bindings.ids);
				ids.resource = a_pass.recording.Resolve(a_pass.bindings.ids.Resource()).GetHandle();
				ids.loadOp = a_pass.prepared.phaseTwo ? rhi::LoadOp::Load : rhi::LoadOp::Clear;
				ids.clear.rgba[3] = 0.0f;  // all zero: no ID
				rhi::PassBeginInfo idBegin = a_pass.begin;
				idBegin.colors = { &ids, 1u };
				idBegin.debugName = "DCLF IDs";
				a_pass.BeginDraws(idBegin);
				for (const auto& call : frame.zPlan->calls)
					if (writesIds(call))
						drawCall(call, call.foliageIds, false);
				a_pass.DrawFamilies(true, familyPass);
				commands.EndPass();
			}
			// Draw the twins again without the offset into Terrain Blending's terrain depth. BlendPrepassDepths reads it after this epoch.
			if (terrainNear && a_pass.prepared.terrainDepth) {
				rhi::DepthAttachment terrainDepth = a_pass.depth;
				terrainDepth.dsv = a_pass.recording.View(a_pass.bindings.terrainDepth);
				rhi::PassBeginInfo terrainBegin = a_pass.begin;
				terrainBegin.depth = &terrainDepth;
				terrainBegin.debugName = "DCLF terrain depth";
				a_pass.BeginDraws(terrainBegin);
				a_pass.BindPool();
				for (const auto& call : frame.zPlan->calls)
					if (call.terrainNear)
						drawCall(call, call.pipeline, false);
				commands.EndPass();
			}
		}

		/** @brief Whether any bucket draws the second pass's range a_slot. */
		bool RangeDrawn(const PlainBucketPlan& a_plan, std::uint32_t a_slot)
		{
			const auto holds = [](const std::vector<PlainBucketPlan::PlainBucket>& a_buckets, std::uint32_t a_group) {
				return std::ranges::any_of(a_buckets, [&](const PlainBucketPlan::PlainBucket& a_bucket) { return a_bucket.group == a_group; });
			};
			return a_slot < kDecalGroups ? holds(a_plan.decals, a_slot + 1) : holds(a_plan.terrain, a_slot - kDecalGroups + 1);
		}

		/**
		 * @brief The colour segment's draws: decal depth, main draws and families, then the second pass. The main pass tests EQUAL against
		 * the Z-prepass and writes no depth.
		 * Opaque decal depth goes first, so a host fragment under an opaque decal fails EQUAL as with the engine's decal group.
		 */
		void RecordColourDraws(const MainRecording& a_pass, std::array<rhi::ColorAttachment, kColorTargets>& a_colors)
		{
			void* const nvCommands = GpuCounters::CommandBufferRangesActive() ? rhi::vulkan::get_cmd_list(a_pass.commands) : nullptr;
			rhi::PassBeginInfo mainBegin = a_pass.begin, decalBegin = a_pass.begin, decalDepthBegin = a_pass.begin;
			mainBegin.colors = { a_colors.data(), a_pass.prepared.targetCount };
			mainBegin.debugName = "DCLF main opaque";
			decalBegin.colors = { a_colors.data(), a_pass.prepared.targetCount };
			decalBegin.debugName = "DCLF decals";
			decalDepthBegin.debugName = "DCLF decal depth";  // depth only
			const auto& frame = a_pass.frame;
			const auto& plan = *frame.plainPlan;
			bool anyDecals = false;      // any range of the second pass drawn
			bool anyDecalDepth = false;  // any depth-prepass range drawn
			for (const auto& range : Extensions::MainRanges().drawn)
				if (RangeDrawn(plan, range.slot)) {
					anyDecals = true;
					anyDecalDepth = anyDecalDepth || range.depthPrepass;
				}
			auto& commands = a_pass.commands;
			// Each timestamp range is also a debug label, so a profiler that reads labels (RGP, Nsight) names the colour pass's parts.
			const bool labels = commands.SupportsDebugLabels();
			auto subRange = [&](const char* a_name) {
				static constexpr float kMint[4] = { 0.1f, 0.74f, 0.61f, 1.0f };
				if (labels)
					commands.vt->beginDebugLabel(&commands, kMint, a_name);
				return GpuCounters::PushCommandBufferRange(nvCommands, a_name);
			};
			auto endSubRange = [&](bool a_pushed) {
				GpuCounters::PopCommandBufferRange(nvCommands, a_pushed);
				if (labels)
					commands.vt->endDebugLabel(&commands);
			};
			const RenderGraph::BufferRef sequencesRef = SceneRenderer::Draws::RecordingBufferRef(a_pass.recording, a_pass.bindings.sequences);
			const auto counts = a_pass.recording.Resolve(a_pass.bindings.plainCounts).GetHandle();
			auto beginPass = [&](const rhi::PassBeginInfo& a_begin) {
				a_pass.BeginDraws(a_begin);
				a_pass.BindPool();
			};
			auto draw = [&](std::uint32_t a_first, rhi::PipelineHandle a_pipeline, std::uint32_t a_countWord, std::uint32_t a_capacity) {
				RecordBucketDraw(commands, PlainColourDraws(frame.indirect), a_pass.sequences, sequencesRef, a_first, a_pipeline, counts, a_countWord, a_capacity);
			};
			auto decalDraws = [&](std::uint32_t a_slot, bool a_depth) {
				for (std::size_t b = 0; b < plan.decals.size(); ++b) {
					const auto& bucket = plan.decals[b];
					if (bucket.group == a_slot + 1)
						draw(bucket.first + bucket.capacity, a_depth ? frame.indirect.plainDepth[bucket.set] : frame.indirect.plainColour[bucket.set], plan.DecalCountWord(b),
							bucket.capacity);
				}
			};
			if (anyDecalDepth) {
				const bool part = subRange("cs.dclf.colour.decal-depth");
				beginPass(decalDepthBegin);
				for (const auto& range : Extensions::MainRanges().drawn)
					if (range.depthPrepass)
						decalDraws(range.slot, true);
				commands.EndPass();
				endSubRange(part);
			}
			const bool mainPart = subRange("cs.dclf.colour.main");
			beginPass(mainBegin);
			{
				const bool drawPart = subRange("cs.dclf.colour.main-draws");
				// Each bucket's label is its pipeline's name in the capture's pipelines.csv, so a profile splits the main draws by pipeline.
				static constexpr float kSlate[4] = { 0.45f, 0.55f, 0.75f, 1.0f };
				// The main buckets use the same pulled vertex stage as the Z-prepass, so the EQUAL depth test holds.
				for (std::size_t b = 0; b < plan.main.size(); ++b) {
					const auto& bucket = plan.main[b];
					const auto pipeline = frame.indirect.plainColour[bucket.set];
					if (labels) {
						const auto name = PipelineCensus::Census().NameOf((std::uint64_t(pipeline.index) << 32) | pipeline.generation);
						commands.vt->beginDebugLabel(&commands, kSlate, fmt::format("cs.dclf.colour.bucket {}: {}", b, name.empty() ? std::string("unnamed pipeline") : name).c_str());
					}
					draw(bucket.first, pipeline, plan.MainCountWord(b), bucket.capacity);
					if (labels)
						commands.vt->endDebugLabel(&commands);
				}
				endSubRange(drawPart);
			}
			// A draw family's colour tests EQUAL against its Z-prepass draw, under the Z-prepass layout.
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				if (a_pass.prepared.families[f].drawn && !Extensions::Resolves(f)) {
					const bool familyPart = subRange(Extensions::DrawFamilies()[f].colourRange.data());
					a_pass.BindFrame();
					a_pass.DrawFamily(f, Api::DrawFamilyPass::Colour);
					endSubRange(familyPart);
				}
			commands.EndPass();
			endSubRange(mainPart);

			// The second pass draws decals after every opaque draw, in engine order, LESS_EQUAL with the engine's decal bias.
			// Terrain Blending's terrain and no-blend meshes go before the blended group, as that feature replays them.
			if (anyDecals) {
				const bool decalPart = subRange("cs.dclf.colour.decals");
				beginPass(decalBegin);
				// Terrain groups are unsorted, so their buckets draw in any order.
				for (const auto& range : Extensions::MainRanges().drawn) {
					const bool groupPart = subRange(range.colourRange.c_str());
					if (range.slot < kDecalGroups)
						decalDraws(range.slot, false);
					else
						for (std::size_t b = 0; b < plan.terrain.size(); ++b)
							if (plan.terrain[b].group == range.slot - kDecalGroups + 1)
								draw(plan.terrain[b].first, frame.indirect.plainColour[plan.terrain[b].set], plan.TerrainCountWord(b), plan.terrain[b].capacity);
					endSubRange(groupPart);
				}
				commands.EndPass();
				endSubRange(decalPart);
			}
		}
	}

	class MainOpaquePass final : public org::TypedRenderGraphPass<MainOpaquePass, PreparedDraws, PassBindings>
	{
	public:
		// a_phaseTwo draws what the rebuilt HZB brought back, in the depth shape only.
		MainOpaquePass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment, bool a_depth, bool a_interior, bool a_phaseTwo = false) :
			resources(std::move(a_resources)), segment(a_segment), depth(a_depth), phaseTwo(a_phaseTwo), interior(a_interior) {}

		PassBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			PassBindings bindings{};
			if (!depth)
				for (std::uint32_t i = 0; i < resources->targetCount; ++i)
					bindings.targets[i] = a_builder.RenderTarget(resources->native[i]).View();
			bindings.depth = a_builder.DepthReadWrite(resources->nativeDepth).View();
			if (!depth && resources->shadowMask)
				a_builder.ShaderResource(resources->shadowMask, noViews);
			bindings.sequences = a_builder.IndirectArguments(*resources->sequences).Resource();
			if (depth) {
				a_builder.ShaderResource(*resources->sequences, noViews);
				if (resources->scene->vertexStream)
					a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
				bindings.pool = a_builder.IndexBuffer(*resources->pool->indices);
				bindings.bucketCounts = a_builder.IndirectArguments(*resources->zBucketCounts[phaseTwo ? 1 : 0]).Resource();
				if (resources->terrainDepth)
					bindings.terrainDepth = a_builder.DepthReadWrite(resources->terrainDepth).View();
			} else {
				bindings.plainCounts = a_builder.IndirectArguments(*resources->plainCounts).Resource();
				a_builder.ShaderResource(*resources->sequences, noViews);
				bindings.pool = a_builder.IndexBuffer(*resources->pool->indices);
				if (resources->scene->vertexStream)
					a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
			}
			// The depth shape draws with the depth commit's record, which binds nothing the colour commit adds.
			DeclareFrameBuffers(a_builder, *resources, depth ? FrameRecordKind::Depth : FrameRecordKind::Colour);
			a_builder.ShaderResource(resources->frameConstants, noViews);  // the frame record's slots, by address
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				if (depth || !Extensions::Resolves(f)) {
					Api::DrawFamilyDeclare declare{ .builder = a_builder, .scene = *resources->scene, .view = nullptr, .arguments = std::span(&bindings.familyArguments[f], 1), .indices = &bindings.familyIndices[f], .depth = depth };
					Extensions::DrawFamilies()[f].main.declare(declare);
					bindings.familyRows[f] = declare.row;
				}
			// An interior's graph has none of the passes that light pixels from their IDs.
			if (depth && !interior)
				bindings.ids = a_builder.RenderTarget(::RenderGraph::AnchorPasses::TextureOf(*resources->scene->drawIds)).View();
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			a_out.push_back(static_cast<std::uint64_t>(segment));
			a_out.push_back(phaseTwo ? 1 : 0);
			// Draw family pipelines live in the shape, which the revision does not see.
			static const std::shared_ptr<const void> kNoPipelines;
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				Extensions::DrawFamilies()[f].main.revision({ *resources->scene, kNoPipelines }, a_out);
		}

		PreparedDraws Prepare(const PassBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			PreparedDraws prepared{};
			auto frame = CurrentFrame(a_preparation, segment);
			if (!frame || (!depth && !frame->plainPlan) || !frame->indirect.valid)
				return prepared;
			prepared.phaseTwo = phaseTwo;
			prepared.zPrepass = depth;
			prepared.framePushWords = MainFramePushWords(resources->frameConstantsAddress, resources->frameConstantsRef, resources->frameBlocks.get());
			prepared.frameTextures = resources->frameBlocks ? resources->frameBlocks->textures : nullptr;
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				if (const auto family = static_cast<Api::DrawFamily>(f); FamilySetUp(*resources->scene, family))
					prepared.families[f] = { frame->families[f], a_bindings.familyRows[f] };
			prepared.ids = depth && HasIdTarget(a_preparation, a_bindings.ids);
			for (std::size_t f = 0; depth && f < Extensions::kDrawFamilies; ++f)
				if (Extensions::Resolves(f) && !prepared.ids)
					prepared.families[f] = {};
			prepared.frame = std::move(frame);
			prepared.targetCount = resources->targetCount;
			if (prepared.zPrepass && resources->terrainDepth)
				prepared.terrainDepth = true;
			return prepared;
		}

		static void Record(const PassBindings& a_bindings, const PreparedDraws& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.frame)
				return;
			const auto& frame = *a_prepared.frame;
			auto& commands = a_recording.Commands();
			commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
			const auto sequences = a_recording.Resolve(a_bindings.sequences).GetHandle();
			rhi::PassBeginInfo begin{};
			begin.width = frame.width;
			begin.height = frame.height;
			begin.minDepth = frame.minDepth;
			begin.maxDepth = frame.maxDepth;

			auto depth = LoadedDepth(a_recording, a_bindings.depth);
			begin.depth = &depth;
			begin.debugName = "DCLF depth";
			const MainRecording pass{ a_bindings, a_prepared, a_recording, frame, commands, sequences, begin, depth };
			if (a_prepared.zPrepass) {
				RecordDepthDraws(pass);
				return;
			}
			auto colors = LoadedColours(a_recording, a_bindings.targets, a_prepared.targetCount);
			RecordColourDraws(pass, colors);
		}

	private:
		std::shared_ptr<Resources> resources;
		RenderGraphRuntime::Segment segment;
		bool depth = false;
		bool phaseTwo = false;
		bool interior = false;
	};
}

namespace DCLF::Features::MainView
{
	namespace
	{
		bool DepthShape(const Api::PassContext& a_context)
		{
			return Draws::EpochTraitsOf(a_context.row).index == static_cast<std::uint32_t>(Api::MainShape::Depth);
		}

		std::shared_ptr<org::RenderPass> MainDraws(const Api::PassContext& a_context)
		{
			return std::make_shared<Draws::MainOpaquePass>(a_context.Main(), a_context.segment, DepthShape(a_context), a_context.Interior());
		}

		std::shared_ptr<org::RenderPass> DepthDrawPhaseTwo(const Api::PassContext& a_context)
		{
			return a_context.PhaseTwo() ? std::make_shared<Draws::MainOpaquePass>(a_context.Main(), a_context.segment, DepthShape(a_context), a_context.Interior(), true) : nullptr;
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "main-view.z.depth", .passName = "cs.dclf.z.depth", .kind = Api::PassKind::Render, .make = &MainDraws });
		a_context.RegisterPass({ .key = "main-view.depth-phase2", .passName = "cs.dclf.depth-phase2", .kind = Api::PassKind::Render, .make = &DepthDrawPhaseTwo });
		a_context.RegisterPass({ .key = "main-view.colour", .passName = "cs.dclf.main-opaque", .kind = Api::PassKind::Render, .make = &MainDraws });
	}
}
