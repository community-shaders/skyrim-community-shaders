// Shared pass helpers: the eye fold, DXVK image import, scene buffer registration, the latched copies pass (ORG's), frame
// buffer declaration and the preprocessed indirect draw.

#include "Features/DrawcallLimitFix/Core/Render/Internal.h"
#include "RenderGraph/BufferRefs.h"
#include "Features/DrawcallLimitFix/Core/Render/Passes/DrawHelpers.h"
#include "Features/DrawcallLimitFix/Core/Extensions/SceneResources.h"
#include "Features/DrawcallLimitFix/Core/Render/Epochs/GraphConditions.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "RenderGraph/DxvkImageImport.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Resources/ExternalTextureResource.h>

namespace DCLF::Draws
{
	std::uint64_t RecordingBufferAddress(rhi::ResourceHandle a_buffer)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		return host ? org::host::Device(*host).GetBufferDeviceAddress({ a_buffer, 0 }) : 0;
	}

	RenderGraph::BufferRef RecordingBufferRef(const org::RecordingContext& a_recording, const org::ResourceBindingToken& a_binding)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		return host ? RenderGraph::MakeBufferRef(org::host::Device(*host), a_recording.Resolve(a_binding).GetHandle(), 0, std::source_location::current()) :
		              RenderGraph::BufferRef{};
	}

	void FoldEyeIntoViewProj(const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye, float (&a_out)[16])
	{
		const float eye[3]{ a_eye.x, a_eye.y, a_eye.z };
		FoldCullEye(a_viewProj.data(), eye, a_out);
	}

	FrameAnchors::Texture ImportImage(rhi::Device, ID3D11Texture2D* a_texture, const DxvkOrgInteropImageInfo& a_image, org::TextureDescription a_desc,
		const char* a_name)
	{
		// Share the image's one graph resource with every other importer, so the graph orders all uses and one tracker follows
		// its layout.
		return FrameAnchors::ShareImage(a_texture, a_image, a_desc, a_name ? a_name : "DCLF image");
	}

	void RegisterPlain(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, std::shared_ptr<org::Resource> a_resource)
	{
		a_graph.RegisterResource(std::move(a_id), std::move(a_resource));
	}

	void Register(org::RenderGraph& a_graph, org::ResourceIdentifier a_id, const FrameAnchors::Texture& a_texture)
	{
		if (const auto& slot = a_texture.Slot()) {
			if (!a_graph._resolverMap.contains(a_id))
				a_graph.RegisterResolver(std::move(a_id), slot);
		} else if (a_texture.Plain()) {
			a_graph.RegisterResource(std::move(a_id), a_texture.Plain());
		}
	}

	void DrawSort::Register(org::RenderGraph& a_graph) const
	{
		for (const auto& buffer : { counts, offsets, blockSums })
			a_graph.RegisterResource(org::ResourceIdentifier(buffer->GetName()), buffer);
	}

	void RegisterSceneBuffers(org::RenderGraph& a_graph, const SceneBuffers& a_scene)
	{
		if (a_scene.pool) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.index-pool"), a_scene.pool->indices);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.pool-firsts"), a_scene.pool->firsts);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.pool-copies"), a_scene.pool->copies);
		}
		// The features' scene resources, the root state buffers among them. The visibility readback is made only with their rows.
		Extensions::RegisterSceneResources(a_graph, a_scene.sceneResources);
		if (a_scene.visibilityEvents) {
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-events"), a_scene.visibilityEvents);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-root-reported"), a_scene.visibilityRootReported);
			Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility-object-reported"), a_scene.visibilityObjectReported);
		}
	}

	std::shared_ptr<org::RenderPass> MakeLatchedCopiesPass(const GraphConditions& a_conditions, std::function<std::vector<LatchedTarget>()> a_targets,
		std::function<LatchedSource(const org::PassPrepareContext&)> a_source, std::atomic<std::shared_ptr<const std::vector<const void*>>>* a_declared)
	{
		// A CPU pipeline graph's pass copies no zeroed count lists, since nothing in a CPU frame reads them.
		return org::MakeLatchedCopiesPass(!a_conditions.cpuPipeline, std::move(a_targets), std::move(a_source), a_declared);
	}

	namespace
	{
		/** @brief The groups of frame record registers from t16 up that a commit fills. Those it leaves out hold the null texture. */
		struct FrameRecordReads
		{
			bool frameBuffers = false;   // the latched frame buffer copies
			bool graphBuffers = false;   // the frame graph buffers, such as Light Limit Fix's lights
			bool frameTextures = false;  // the frame textures, the character light's noise (t125) and the precipitation occlusion (t70)
		};

		// By FrameRecordKind. A depth commit fills none of these groups (Uploads.cpp, ResolveFrameTextures), so a Z-prepass draw
		// reads only the record's own buffers. Its shaders agree. Lighting's DCLF_DEPTH_ONLY build keeps only the alpha test.
		// Grass's RenderDepth reads its diffuse alpha and, from its draw row, the collision texture.
		constexpr std::array<FrameRecordReads, 2> kFrameRecordReads{ {
			{},
			{ .frameBuffers = true, .graphBuffers = true, .frameTextures = true },
		} };
	}

	Extensions::DeclaredReads DeclareFrameBuffers(org::PassBuilder& a_builder, const Resources& a_resources, FrameRecordKind a_kind, bool a_lights)
	{
		const auto& filled = kFrameRecordReads[static_cast<std::size_t>(a_kind)];
		const std::span<const org::SrvView> noViews{};
		for (const auto& frameBuffer : a_resources.frameBuffers)
			if (filled.frameBuffers)
				a_builder.ShaderResource(frameBuffer.copy, noViews);
		// The frame graph buffers on the graph, such as Light Limit Fix's lights, light list and grid, each with the view
		// whose index the commit latches.
		const auto graphBuffers = Extensions::RegisteredFrameGraphBuffers();
		Extensions::DeclaredReads reads;
		for (std::size_t b = 0; filled.graphBuffers && a_lights && b < graphBuffers.size(); ++b)
			if ((a_resources.graphBuffers >> b) & 1)
				for (std::uint32_t r = 0; r < graphBuffers[b].count; ++r)
					Extensions::DeclarePublishedRead(a_builder, graphBuffers[b].resources[r], reads);
		if (filled.frameTextures) {
			// Declare the frame textures' published ids so the graph orders these reads after the producers' writes.
			Extensions::DeclareGraphTextures(a_builder, Extensions::ColourGraphTextureIds(), reads);
			// The character light's noise, whichever HDR downsample level the engine names this frame.
			Extensions::DeclareGraphTextures(a_builder, Extensions::CharacterLightGraphTextureIds(), reads);
			// Wetness Effects' precipitation occlusion (t70), the engine's depth target once published.
			Extensions::DeclareGraphTextures(a_builder, Extensions::PrecipitationOcclusionGraphTextureIds(), reads);
		}
		// Every caller draws with the frame record bound, whose shaders read t117 and t121-t123 and the payload's rows.
		FrameValues::Get().DeclareReads(a_builder);
		DeclarePayloadReads(a_builder);
		return reads;
	}

	void DeclarePayloadReads(org::PassBuilder& a_builder)
	{
		PayloadPools::DeclareReads(a_builder);
	}

	void RecordPreprocessedDraws(org::PassRecordContext& a_recording, PreprocessStates& a_preprocess, const rhi::PassBeginInfo& a_begin, rhi::DescriptorHeapHandle a_resourceHeap,
		rhi::DescriptorHeapHandle a_samplerHeap, rhi::PipelineLayoutHandle a_layout, const std::array<std::uint32_t, kFramePushWords>& a_push, rhi::ResourceHandle a_arguments,
		std::span<const IndirectCall> a_calls, const char* a_preprocessRange)
	{
		if (a_calls.empty())
			return;
		auto& commands = a_recording.Commands();
		void* const nvCommands = GpuCounters::CommandBufferRangesActive() ? rhi::vulkan::get_cmd_list(commands) : nullptr;
		auto beginDrawPass = [&](rhi::CommandList& a_list) {
			a_list.SetDescriptorHeaps(a_resourceHeap, a_samplerHeap);
			a_list.BeginPass(a_begin);
			a_list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
			a_list.BindLayout(a_layout);
			a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_push.data());
		};
		if (std::ranges::none_of(a_calls, CallDrawable))
			return;
		// Preprocess every call before the pass with the execution's exact state, then execute them in order.
		auto& state = a_preprocess.Begin(a_recording.Run());
		beginDrawPass(state);
		const bool preprocessRange = nvCommands && a_preprocessRange && GpuCounters::PushCommandBufferRange(nvCommands, a_preprocessRange);
		for (const auto& call : a_calls) {
			const bool callRange = nvCommands && call.preprocessRange && GpuCounters::PushCommandBufferRange(nvCommands, call.preprocessRange);
			commands.PreprocessIndirect(state, call.signature, a_arguments, call.argumentsOffset, call.counts, call.countOffset, call.capacity);
			if (nvCommands)
				GpuCounters::PopCommandBufferRange(nvCommands, callRange);
		}
		if (nvCommands)
			GpuCounters::PopCommandBufferRange(nvCommands, preprocessRange);
		state.EndPass();
		state.End();
		beginDrawPass(commands);
		for (const auto& call : a_calls) {
			const bool range = nvCommands && call.range && GpuCounters::PushCommandBufferRange(nvCommands, call.range);
			commands.ExecuteIndirect(call.signature, a_arguments, call.argumentsOffset, call.counts, call.countOffset, call.capacity);
			if (nvCommands)
				GpuCounters::PopCommandBufferRange(nvCommands, range);
		}
		commands.EndPass();
	}

	bool CallDrawable(const IndirectCall& a_call)
	{
		if (a_call.signature.valid())
			return true;
		static std::atomic<std::uint32_t> logged{ 0 };
		if (logged.fetch_add(1) < 4)
			logger::error("[DCLF] a device-generated call without a signature (capacity {}): skipped, its draws are not drawn", a_call.capacity);
		return false;
	}

	void RecordPreprocessedDraw(org::PassRecordContext& a_recording, PreprocessStates& a_preprocess, const rhi::PassBeginInfo& a_begin, rhi::DescriptorHeapHandle a_resourceHeap,
		rhi::DescriptorHeapHandle a_samplerHeap, rhi::PipelineLayoutHandle a_layout, const std::array<std::uint32_t, kFramePushWords>& a_push, rhi::CommandSignatureHandle a_signature,
		rhi::ResourceHandle a_arguments, std::uint64_t a_argumentsOffset, rhi::ResourceHandle a_counts, std::uint64_t a_countOffset, std::uint32_t a_capacity)
	{
		const IndirectCall call{ a_signature, a_argumentsOffset, a_counts, a_countOffset, a_capacity };
		RecordPreprocessedDraws(a_recording, a_preprocess, a_begin, a_resourceHeap, a_samplerHeap, a_layout, a_push, a_arguments, std::span(&call, 1));
	}
}
