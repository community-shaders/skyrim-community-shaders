#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Render/Revision/Shapes.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include "Features/RemoteControl/GpuCounters.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/PreparedTablePublisher.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>
#include <rhi_interop_vulkan.h>

#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief Hands out the frame's caster rows, which the culling writes and the views' draws read. */
	static std::shared_ptr<org::RenderPass> MakeShadowCasterRowsPass(std::shared_ptr<ShadowResources> a_resources)
	{
		using Constants = BuildDrawsConstants;
		org::services::DispatchPassDesc<Constants> desc;
		desc.declare = [resources = a_resources](org::PassBuilder& a_builder, auto& a_views) {
			a_views.Bind(&Constants::visibilityIndex, a_builder.UnorderedAccess(*resources->casterRows).View());
			a_views.Bind(&Constants::sequencesIndex, a_builder.UnorderedAccess(*resources->casterFirsts).View());
			a_views.Bind(&Constants::countIndex, a_builder.UnorderedAccess(resources->casterRowsUsed).View());
		};
		desc.prepare = [resources = std::move(a_resources)](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<Constants> dispatch;
			const auto frame = CurrentShadowFrame(a_preparation);
			if (!frame || frame->views.empty() || !frame->latch)
				return dispatch;
			dispatch.kernel = resources->assignCasterRows;
			dispatch.latch = frame->latch;
			dispatch.latchOffset = frame->latchLayout.RowsInputsOffset();
			dispatch.latchedGroups = frame->latchLayout.RowsDispatchOffset();
			// The rows the revision's version of the caster rows holds.
			dispatch.constants.casterRowCapacity = static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, resources->casterRows));
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}

	struct ShadowBuildBindings
	{
		std::vector<org::DeclaredViewToken> drawArgs, count, bucketCounts;  // per view slot
		org::DeclaredViewToken casterRows, casterFirsts;
		org::DeclaredViewToken poolFirsts;
		org::DeclaredViewToken fadeRoots;
		org::DeclaredViewToken objectGates;  // the cull binding ObjectGates: a portal-strict light's casters' gates
	};

	struct ShadowBuildPrepared
	{
		std::shared_ptr<const ComputeProgram> program;
		std::shared_ptr<const org::LatchBlock> latch;
		// latchOffset is set at record time.
		BuildDrawsConstants constants{};
		std::uint32_t dispatchOffset = 0;  // ShadowLatchLayout::BuildDispatchOffset
		std::uint32_t views = 0;
		bool fadeRoots = false;  // the fade roots' rows are bound (their view's index)
	};

	/**
	 * @brief The shadow views' culling: BuildDrawsCS frustum-only, every view of the epoch in one dispatch.
	 * x runs over the shadow list's inputs, y over the views' table, and each thread writes its view's slot.
	 */
	class ShadowBuildDrawsPass final : public org::TypedRenderGraphPass<ShadowBuildDrawsPass, ShadowBuildPrepared, ShadowBuildBindings>
	{
	public:
		ShadowBuildDrawsPass(std::shared_ptr<ShadowResources> a_resources, std::shared_ptr<const ShadowSlotBuffers> a_slots) :
			resources(std::move(a_resources)), slots(std::move(a_slots)), viewTable("cs.dclf.shadow.build-views") {}

		ShadowBuildBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			ShadowBuildBindings bindings{};
			Extensions::DeclareCullBindingPublications(a_builder, *resources->scene, { Api::CullBindingSlot::StrictGates });
			bindings.casterRows = a_builder.UnorderedAccess(*resources->casterRows).View();
			bindings.casterFirsts = a_builder.ShaderResource(*resources->casterFirsts).View();
			// The live vectors grow on the render thread, so use the build state's copy.
			for (std::size_t s = 0; s < slots->drawArgs.size(); ++s) {
				bindings.drawArgs.push_back(slots->OwnsDrawArgs(s) ? a_builder.UnorderedAccess(*slots->drawArgs[s]).View() : bindings.drawArgs[slots->drawArgsOwner[s]]);
				bindings.count.push_back(a_builder.UnorderedAccess(slots->count[s]).View());
				bindings.bucketCounts.push_back(a_builder.UnorderedAccess(*slots->bucketCounts[s]).View());
			}
			bindings.poolFirsts = a_builder.ShaderResource(*resources->pool->firsts).View();
			// Casters under owned roots follow FadeStateCS's state, occluders their roots' OnVisible. The states are last frame's.
			if (const auto& roots = Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, *resources->scene))
				bindings.fadeRoots = a_builder.ShaderResource(*roots).View();
			if (const auto& gates = Extensions::CullBindingBuffer(Api::CullBindingSlot::ObjectGates, *resources->scene))
				bindings.objectGates = a_builder.ShaderResource(*gates).View();
			FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadRowSets);
			Draws::DeclarePayloadReads(a_builder);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(FadeRows() ? 1u : 0u); }

		ShadowBuildPrepared Prepare(const ShadowBuildBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			ShadowBuildPrepared prepared{};
			const auto frame = CurrentShadowFrame(a_preparation);
			if (!frame || frame->views.empty() || !resources->buildDraws || !frame->latch)
				return prepared;
			std::vector<ShadowBuildView> rows;
			rows.reserve(frame->views.size());
			for (std::size_t i = 0; i < frame->views.size(); ++i) {
				const auto& view = frame->views[i];
				if (!ShadowBuildRow(*frame, i) || view.slot >= a_bindings.drawArgs.size())
					continue;
				ShadowBuildView row{};
				row.latchAt = view.slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch));
				row.drawArgsIndex = a_preparation.Resolve(a_bindings.drawArgs[view.slot]).index;
				row.casterRowsIndex = a_preparation.Resolve(a_bindings.casterRows).index;
				row.casterFirstsIndex = a_preparation.Resolve(a_bindings.casterFirsts).index;
				row.countIndex = a_preparation.Resolve(a_bindings.count[view.slot]).index;
				row.bucketCountsIndex = a_preparation.Resolve(a_bindings.bucketCounts[view.slot]).index;
				rows.push_back(row);
			}
			if (rows.empty())
				return prepared;
			prepared.program = resources->buildDraws;
			prepared.latch = frame->latch;
			prepared.dispatchOffset = frame->latchLayout.BuildDispatchOffset();
			prepared.views = static_cast<std::uint32_t>(rows.size());
			auto& constants = prepared.constants;
			constants.sequencesIndex = viewTable.Publish(a_preparation, std::span<const ShadowBuildView>(rows));
			constants.countIndex = prepared.views;
			constants.materialRowStride = static_cast<std::uint32_t>(kConstantAlignment);
			constants.phaseBits = 0;
			prepared.fadeRoots = FadeRows();
			return prepared;
		}

		static void Record(const ShadowBuildBindings& a_bindings, const ShadowBuildPrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.program || !a_prepared.latch || !a_prepared.views)
				return;
			auto constants = a_prepared.constants;
			SetLatchWords(constants, *a_prepared.latch, a_recording.Run());
			constants.poolFirstsIndex = a_recording.Index(a_bindings.poolFirsts);
			constants.fadeRootsIndex = a_prepared.fadeRoots ? a_recording.Index(a_bindings.fadeRoots) : 0u;
			constants.objectGatesIndex = a_bindings.objectGates.layout ? a_recording.Index(a_bindings.objectGates) : 0u;
			a_prepared.program->DispatchIndirect(a_recording, ConstantWords(constants), *a_prepared.latch, a_prepared.dispatchOffset);
		}

	private:
		bool FadeRows() const { return RootRowsCurrent(*resources->scene); }

		std::shared_ptr<ShadowResources> resources;
		std::shared_ptr<const ShadowSlotBuffers> slots;  // the build state's (BuildState::shadowSlots)
		// One upload-heap buffer per distinct content, each kept by the packets naming it.
		org::PreparedTablePublisher viewTable;
	};

	struct ShadowPassBindings
	{
		std::array<std::vector<org::DeclaredViewToken>, kShadowDepthTargets> depthViews{};
		std::vector<org::ResourceBindingToken> drawArgs, bucketCounts;  // per view slot
		org::ResourceBindingToken casterRows;                           // read by address (DCLF_PULLED)
		org::ResourceBindingToken pool;                                 // the index pool (IndexPool)
		org::ResourceBindingToken constants, viewBlocks;
	};

	struct ShadowPrepared
	{
		std::shared_ptr<const ShadowFrame> frame;
		std::vector<std::uint32_t> views;           // indices into frame->views
		std::array<std::uint32_t, 3> blockViews{};  // SharedData, FeatureData, the frame record
		bool blockViewsMade = false;
	};

	/**
	 * @brief Draws each view's culled sequences into its slice and viewport.
	 * The shadow map slices are cleared before this pass (ShadowMapsNative.cpp). The occlusion maps are cleared here.
	 */
	class ShadowViewPass final : public org::TypedRenderGraphPass<ShadowViewPass, ShadowPrepared, ShadowPassBindings>
	{
	public:
		ShadowViewPass(std::shared_ptr<ShadowResources> a_resources, std::shared_ptr<const ShadowSlotBuffers> a_slots) :
			resources(std::move(a_resources)), slots(std::move(a_slots)) {}

		ShadowPassBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};
			ShadowPassBindings bindings{};
			for (std::uint32_t i = 0; i < kShadowDepthTargets; ++i) {
				if (slots->depth[i]) {
					bindings.depthViews[i].reserve(slots->depthLayers[i]);
					for (std::uint32_t slice = 0; slice < slots->depthLayers[i]; ++slice)
						bindings.depthViews[i].push_back(a_builder.DepthReadWrite(slots->depth[i], org::DsvView{ UINT32_MAX, 0, slice }).View());
				}
			}
			bindings.casterRows = a_builder.ShaderResource(*resources->casterRows, noViews).Resource();
			for (std::size_t s = 0; s < slots->drawArgs.size(); ++s) {
				bindings.drawArgs.push_back(slots->OwnsDrawArgs(s) ? a_builder.IndirectArguments(*slots->drawArgs[s]).Resource() : bindings.drawArgs[slots->drawArgsOwner[s]]);
				bindings.bucketCounts.push_back(a_builder.IndirectArguments(*slots->bucketCounts[s]).Resource());
			}
			bindings.constants = a_builder.ShaderResource(resources->constants, noViews).Resource();
			bindings.viewBlocks = a_builder.ShaderResource(*resources->viewBlocks.buffer, noViews).Resource();
			if (resources->scene->vertexStream)
				a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
			bindings.pool = a_builder.IndexBuffer(*resources->pool->indices);
			FrameValues::Get().DeclareReads(a_builder);
			Draws::DeclarePayloadReads(a_builder);
			// The sun's window-clip casters read their view's clip texture by the index in its view block.
			(void)Extensions::DeclareGraphTextures(a_builder, Extensions::SunCasters().clipIds);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		ShadowPrepared Prepare(const ShadowPassBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			ShadowPrepared prepared{};
			auto frame = CurrentShadowFrame(a_preparation);
			if (!frame || frame->views.empty() || !frame->indirect.valid)
				return prepared;
			for (std::uint32_t i = 0; i < frame->views.size(); ++i) {
				const auto& view = frame->views[i];
				// A view the variant's frames leave unused has a zero latch, with nothing to draw or load.
				if (i < 64 && !((frame->activeViews >> i) & 1))
					continue;
				// Without a caster an occlusion map still has to be cleared, or it keeps those of the last place.
				if (!view.capacity && !IsOcclusionTarget(view.target))
					continue;
				if (view.slot >= a_bindings.drawArgs.size() || view.target >= kShadowDepthTargets || !slots->depth[view.target])
					continue;
				// Use the declared slices. A target grown since has slices these bindings cannot name.
				if (view.slice >= slots->depthLayers[view.target] || view.slice >= a_bindings.depthViews[view.target].size())
					continue;
				prepared.views.push_back(i);
			}
			if (!prepared.views.empty())
				prepared.frame = std::move(frame);
			prepared.blockViews = resources->blockViewIndices;
			prepared.blockViewsMade = resources->blockViews != nullptr;
			return prepared;
		}

		static void Record(const ShadowPassBindings& a_bindings, const ShadowPrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.frame)
				return;
			const auto& frame = *a_prepared.frame;
			auto& commands = a_recording.Commands();
			commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
			std::vector<rhi::DepthAttachment> depths(a_prepared.views.size());
			std::vector<rhi::PassBeginInfo> begins(a_prepared.views.size());
			for (std::size_t i = 0; i < a_prepared.views.size(); ++i) {
				const auto& view = frame.views[a_prepared.views[i]];
				auto& begin = begins[i];
				begin.x = view.x;
				begin.y = view.y;
				begin.width = view.width;
				begin.height = view.height;
				begin.minDepth = view.minDepth;
				begin.maxDepth = view.maxDepth;
				// A shadow map's slice is already cleared. An occlusion map is not, so it starts cleared to the far plane.
				auto& depth = depths[i];
				depth.dsv = a_recording.View(a_bindings.depthViews[view.target][view.slice]);
				depth.depthLoad = IsOcclusionTarget(view.target) ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
				depth.clear.type = rhi::ClearValueType::DepthStencil;
				depth.clear.depthStencil = { 1.0f, 0 };
				depth.depthStore = rhi::StoreOp::Store;
				depth.stencilLoad = rhi::LoadOp::Load;
				depth.stencilStore = rhi::StoreOp::Store;
				begin.depth = &depth;
				begin.debugName = IsOcclusionTarget(view.target) ? "DCLF occlusion map" : "DCLF shadow view";
			}
			// A plain indirect draw cannot bind its own vertex buffer, so the vertex stage fetches through its first instance's caster row
			// (Utility.hlsl, DCLF_PULLED).
			const RenderGraph::BufferRef casterRowsRef = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.casterRows);
			auto split = [](std::uint32_t* a_words, std::uint64_t a_value) {
				a_words[0] = static_cast<std::uint32_t>(a_value);
				a_words[1] = static_cast<std::uint32_t>(a_value >> 32);
			};
			const rhi::IndexBufferView pool{ a_recording.Resolve(a_bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt };  // the whole buffer
			// D3D12's layout holds root constants only, so push words name blocks by ref and by constant buffer view
			// (DCLF_D3D12_SHADOW_FRAME). Vulkan's layout reads the shape's addresses.
			const bool d3d12 = ::RenderGraph::Backend::IsD3D12();
			RenderGraph::BufferRef viewBlocksRef, constantsRef;
			if (d3d12) {
				viewBlocksRef = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.viewBlocks);
				constantsRef = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.constants);
				if (!viewBlocksRef || !constantsRef || !a_prepared.blockViewsMade)
					::RenderGraph::Fatal("Drawcall Limit Fix", "the D3D12 shadow views have no buffer view ref of the view blocks or the constants, or no SharedData view");
			}
			auto viewPush = [&](const ShadowFrameView& a_view) {
				auto push = a_view.push;
				if (d3d12) {
					auto ref = [&](std::uint32_t a_word, RenderGraph::BufferRef a_ref) {
						push[a_word] = a_ref.viewSlot;
						push[a_word + 1] = a_ref.byteOffset;
					};
					const RenderGraph::BufferRef viewBlock = viewBlocksRef + std::uint64_t(a_view.slot) * kShadowViewSlotBytes;
					ref(kShadowPushViewBlock, viewBlock);
					ref(kShadowPushPerFrame, viewBlock + kShadowPerFrameOffset);
					ref(kShadowPushZeros, constantsRef + kShadowArenaBlocksOffset);  // the zero block heads the arena (ShadowArenaBlocksOf)
					push[kShadowPushSharedData] = a_prepared.blockViews[0];
					push[kShadowPushRecordView] = a_prepared.blockViews[2];
					push[kShadowPushFeatureData] = a_prepared.blockViews[1];
					push[kShadowPushFeatureData + 1] = 0;
				}
				return push;
			};
			// The instance word signature (D3D12 below Shader Model 6.8) also reads the word before the arguments. Else only the arguments.
			const std::uint64_t argumentsOffset = ::RenderGraph::Backend::D3D12InstanceWord() ? 0u : kShadowDrawArgumentsOffset;
			void* const nvCommands = GpuCounters::CommandBufferRangesActive() ? rhi::vulkan::get_cmd_list(commands) : nullptr;
			std::uint32_t recordedDraws = 0;
			static constexpr const char* kViewRanges[] = { "cs.dclf.shadow.view-0", "cs.dclf.shadow.view-1", "cs.dclf.shadow.view-2", "cs.dclf.shadow.view-3",
				"cs.dclf.shadow.view-4", "cs.dclf.shadow.view-5", "cs.dclf.shadow.view-6", "cs.dclf.shadow.view-7+" };
			for (std::size_t i = 0; i < a_prepared.views.size(); ++i) {
				const auto& view = frame.views[a_prepared.views[i]];
				const char* range = IsOcclusionTarget(view.target) ? "cs.dclf.shadow.occlusion-map" : kViewRanges[std::min<std::size_t>(i, std::size(kViewRanges) - 1)];
				const bool viewRange = nvCommands && GpuCounters::PushCommandBufferRange(nvCommands, range);
				commands.BeginPass(begins[i]);
				commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
				commands.BindLayout(frame.indirect.layout);
				commands.SetIndexBuffer(pool);
				const auto push = viewPush(view);
				commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kShadowPushWords, push.data());
				const auto drawArgs = a_recording.Resolve(a_bindings.drawArgs[view.slot]).GetHandle();
				const auto counts = a_recording.Resolve(a_bindings.bucketCounts[view.slot]).GetHandle();
				const org::services::BucketedDrawSource source{ frame.indirect.drawSignature, drawArgs, kShadowDrawBytes, argumentsOffset, counts, 0 };
				recordedDraws += org::services::RecordBuckets(commands, source, 0, view.buckets,
					[&](rhi::CommandList& a_list, const Draws::ShadowBucket& a_bucket, std::uint64_t) {
						if (a_bucket.pipeline >= frame.indirect.pipelines.size())
							return false;
						std::uint32_t words[kDrawPushWords]{};
						words[kShadowDrawPushSequences] = casterRowsRef.viewSlot;
						words[kShadowDrawPushSequences + 1] = casterRowsRef.byteOffset;
						// 0, as in the Z-prepass's pulled draws: each draw's row is its sequence's.
						split(words + kShadowDrawPushMaterialRows, 0);
						a_list.BindPipeline(frame.indirect.pipelines[a_bucket.pipeline]);
						a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
						return true;
					});
				commands.EndPass();
				if (nvCommands)
					GpuCounters::PopCommandBufferRange(nvCommands, viewRange);
			}
			// A recording replays until its shape changes, so the log stays short.
			if (DCLF::Diagnostics::Observe().stats)
				logger::info("[DCLF] shadow views recorded: {} views, {} indirect draws ({:.1f} a view), view slot {}", a_prepared.views.size(), recordedDraws,
					a_prepared.views.empty() ? 0.0 : double(recordedDraws) / double(a_prepared.views.size()),
					a_prepared.views.empty() ? 0u : frame.views[a_prepared.views[0]].slot);
		}

	private:
		std::shared_ptr<ShadowResources> resources;
		std::shared_ptr<const ShadowSlotBuffers> slots;  // the build state's (BuildState::shadowSlots)
	};
}

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		/** @brief What the views' latched copies write. A CPU pipeline's graph declares no counters, since each adds a barrier to every execution. */
		std::vector<Draws::LatchedTarget> LatchedTargets(const Draws::ShadowResources& a_shadow, const Draws::ShadowSlotBuffers& a_slots, bool a_cpuPipeline)
		{
			std::vector<Draws::LatchedTarget> out{ { nullptr, a_shadow.viewBlocks.buffer }, { a_shadow.constants, nullptr } };
			if (a_cpuPipeline)
				return out;
			out.push_back({ a_shadow.casterRowsUsed, nullptr });
			for (std::size_t s = 0; s < a_slots.count.size(); ++s) {
				out.push_back({ a_slots.count[s], nullptr });
				out.push_back({ nullptr, a_slots.bucketCounts[s] });
			}
			return out;
		}

		std::shared_ptr<org::RenderPass> LatchedCopies(const Api::PassContext& a_context)
		{
			// Read when the pass is declared, which may be after the build.
			return Draws::MakeLatchedCopiesPass(a_context.Conditions(), [shadow = a_context.Shadow(), slots = a_context.Build().shadowSlots, cpu = a_context.Conditions().cpuPipeline] { return LatchedTargets(*shadow, *slots, cpu); }, [](const org::PassPrepareContext& a_preparation) {
				const auto frame = Draws::CurrentShadowFrame(a_preparation);
				return frame ? Draws::LatchedSource{ frame, frame->latched } : Draws::LatchedSource{}; });
		}

		std::shared_ptr<org::RenderPass> IndexPoolCopies(const Api::PassContext& a_context)
		{
			return Draws::MakeShadowIndexPoolPass(a_context.Shadow());
		}

		std::shared_ptr<org::RenderPass> CasterRows(const Api::PassContext& a_context)
		{
			return Draws::MakeShadowCasterRowsPass(a_context.Shadow());
		}

		std::shared_ptr<org::RenderPass> BuildDraws(const Api::PassContext& a_context)
		{
			return std::make_shared<Draws::ShadowBuildDrawsPass>(a_context.Shadow(), a_context.Build().shadowSlots);
		}

		std::shared_ptr<org::RenderPass> ViewDraws(const Api::PassContext& a_context)
		{
			return std::make_shared<Draws::ShadowViewPass>(a_context.Shadow(), a_context.Build().shadowSlots);
		}

		using PassKind = Api::PassKind;
		using PassQueue = Api::PassQueue;

		constexpr Api::PassDef kShadowPasses[] = {
			{ .key = "shadows.latched-copies", .passName = "cs.dclf.shadow.latched-copies", .kind = PassKind::Copy, .make = &LatchedCopies, .cpuPipeline = true },
			{ .key = "shadows.index-pool", .passName = "cs.dclf.shadow.index-pool", .make = &IndexPoolCopies, .cpuPipeline = true },
			{ .key = "shadows.caster-rows", .passName = "cs.dclf.shadow.caster-rows", .make = &CasterRows },
			{ .key = "shadows.build-draws", .passName = "cs.dclf.shadow.build-draws", .make = &BuildDraws },
			{ .key = "shadows.view", .passName = "cs.dclf.shadow.view", .kind = PassKind::Render, .make = &ViewDraws },
		};
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		for (const auto& pass : kShadowPasses)
			a_context.RegisterPass(pass);
	}
}
