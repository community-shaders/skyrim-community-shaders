// The DXVK interop path: D3D11 resources wrapped as Vulkan images with their own views, the guarded Streamline calls, and the
// interop command-buffer ring that tags and evaluates outside the graph. Graph modes and native mode record through the
// post and UI stages' passes instead (StreamlineUpscalers.cpp, StreamlineFrameGen.cpp).

#include "StreamlineInternal.h"

#include "../../Globals.h"
#include "../../RenderGraph/Native/Native.h"
#include "ORGUpscaling.h"

#include <atomic>

using namespace StreamlineDetail;

static sl::Result cs_SetTagForFrame(sl::FrameToken& a_token, const sl::ViewportHandle& a_viewport,
	const sl::ResourceTag* a_tags, uint32_t a_tagCount, VkCommandBuffer a_commandBuffer)
{
	sl::Result result = sl::Result::eErrorExceptionHandler;
	result = g_sl.slSetTagForFrame(a_token, a_viewport, a_tags, a_tagCount, a_commandBuffer);
	return result;
}

static sl::Result cs_EvaluateFeature(sl::Feature a_feature, sl::FrameToken& a_token,
	const sl::ViewportHandle& a_viewport, VkCommandBuffer a_commandBuffer)
{
	sl::Result result = sl::Result::eErrorExceptionHandler;
	const sl::BaseStructure* inputs[] = { &a_viewport };
	result = g_sl.slEvaluateFeature(
		a_feature, a_token, inputs, static_cast<uint32_t>(std::size(inputs)), a_commandBuffer);
	// Streamline replaces a successful evaluate's eOk with eWarnOutOfVRAM while the VRAM budget is exhausted
	// (sl.common's slEvaluateFeatureInternal): the work is recorded and the output written, so it is a success.
	if (result == sl::Result::eWarnOutOfVRAM) {
		static std::atomic<bool> s_logged{ false };
		if (!s_logged.exchange(true))
			logger::warn("[Streamline] evaluating over the VRAM budget (eWarnOutOfVRAM): outputs kept; expect stutter");
		result = sl::Result::eOk;
	}
	return result;
}

namespace StreamlineDetail
{
sl::Result cs_DiscardFSRFrameGenerationPreparedFrame(const sl::ViewportHandle& a_viewport)
{
	sl::Result result = sl::Result::eErrorNotInitialized;
	if (!g_sl.slFSRFrameGenerationDiscardPreparedFrame)
		return result;

	result = g_sl.slFSRFrameGenerationDiscardPreparedFrame(a_viewport);
	return result;
}
}  // namespace StreamlineDetail

namespace StreamlineDetail
{
VkImageAspectFlags cs_ImageAspect(VkFormat a_format)
{
	switch (a_format) {
	case VK_FORMAT_D16_UNORM:
	case VK_FORMAT_X8_D24_UNORM_PACK32:
	case VK_FORMAT_D24_UNORM_S8_UINT:
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_D16_UNORM_S8_UINT:
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return VK_IMAGE_ASPECT_DEPTH_BIT;
	default:
		return VK_IMAGE_ASPECT_COLOR_BIT;
	}
}

// Streamline's Vulkan backend requires a matching VkImageView for every resource.
bool cs_WrapInteropImage(DXVKInterop* a_dxvk, VkDevice a_device, PFN_vkCreateImageView a_createView,
	ID3D11Resource* a_res, sl::Resource& a_out, sl::SubresourceRange& a_subresource,
	VkImageView& a_outView)
{
	a_outView = VK_NULL_HANDLE;
	VkImage image = VK_NULL_HANDLE;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	if (!a_dxvk || !a_dxvk->GetVkImage(a_res, &image, &layout, &info) || image == VK_NULL_HANDLE)
		return false;
	VkImageView view = VK_NULL_HANDLE;
	if (!a_createView)
		return false;
	VkImageViewCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	ci.image = image;
	ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ci.format = info.format;
	ci.subresourceRange.aspectMask = cs_ImageAspect(info.format);
	ci.subresourceRange.levelCount = 1;
	ci.subresourceRange.layerCount = 1;
	const VkResult createResult = a_createView(a_device, &ci, nullptr, &view);
	if (createResult != VK_SUCCESS || view == VK_NULL_HANDLE) {
		view = VK_NULL_HANDLE;
		logger::error("[Streamline] Vulkan image-view creation failed (result {})", static_cast<int>(createResult));
		a_outView = VK_NULL_HANDLE;
		return false;
	}
	a_outView = view;
	a_out = sl::Resource{ sl::ResourceType::eTex2d, image, nullptr, view, static_cast<uint32_t>(layout) };
	a_out.width = info.extent.width;
	a_out.height = info.extent.height;
	a_out.nativeFormat = static_cast<uint32_t>(info.format);
	a_out.mipLevels = info.mipLevels;
	a_out.arrayLayers = info.arrayLayers;
	a_out.usage = static_cast<uint32_t>(info.usage);
	a_out.flags = static_cast<uint32_t>(info.flags);
	a_subresource.aspectMask = ci.subresourceRange.aspectMask;
	a_subresource.baseMipLevel = 0;
	a_subresource.levelCount = 1;
	a_subresource.baseArrayLayer = 0;
	a_subresource.layerCount = 1;
	a_out.next = &a_subresource;
	return true;
}

// a_dxvk/a_resources/a_resourceCount only ever fed the removed quarantine path; they are kept
// so the call sites still read as "these views belong to these resources".
bool cs_DestroyViews([[maybe_unused]] DXVKInterop* a_dxvk, VkDevice a_device,
	PFN_vkDestroyImageView a_destroyImageView, VkImageView* a_views, uint32_t a_count,
	[[maybe_unused]] ID3D11Resource* const* a_resources,
	[[maybe_unused]] uint32_t a_resourceCount)
{
	if (!a_destroyImageView)
		return false;
	for (uint32_t i = 0; i < a_count; ++i) {
		if (a_views[i] == VK_NULL_HANDLE)
			continue;
		a_destroyImageView(a_device, a_views[i], nullptr);
		a_views[i] = VK_NULL_HANDLE;
	}
	return true;
}
}  // namespace StreamlineDetail

static void cs_BarrierUpscalerOutput(VkCommandBuffer a_commandBuffer, const sl::Resource& a_output)
{
	VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
	barrier.oldLayout = static_cast<VkImageLayout>(a_output.state);
	barrier.newLayout = static_cast<VkImageLayout>(a_output.state);
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = static_cast<VkImage>(a_output.native);
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.levelCount = a_output.mipLevels;
	barrier.subresourceRange.layerCount = a_output.arrayLayers;
	vkCmdPipelineBarrier(a_commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
		1, &barrier);
}

namespace StreamlineDetail
{
bool cs_SubmitPresentTags(DXVKInterop* a_dxvk, sl::FrameToken& a_token,
	const sl::ViewportHandle& a_viewport, const sl::ResourceTag* a_tags, uint32_t a_tagCount,
	const VkImageView* a_views, uint32_t a_viewCount,
	ID3D11Resource* const* a_resources, uint32_t a_resourceCount, sl::Result& a_tagResult)
{
	auto transaction = a_dxvk->BeginFrameCommandBuffer();
	if (!transaction) {
		logger::error("[Streamline] present tags: could not acquire an interop command buffer");
		return false;
	}

	a_tagResult = cs_SetTagForFrame(
		a_token, a_viewport, a_tags, a_tagCount, transaction.GetCommandBuffer());
	if (a_tagResult != sl::Result::eOk) {
		logger::error("[Streamline] present tags: slSetTagForFrame failed (result {})",
			static_cast<int>(a_tagResult));
		return false;
	}
	if (!a_dxvk->SubmitFrameCommandBuffer(transaction)) {
		logger::error("[Streamline] present tags: interop submit failed");
		return false;
	}

	a_dxvk->QueueViewsForDeferredDelete(transaction, a_views, a_viewCount);
	a_dxvk->QueueResourcesForDeferredRelease(transaction, a_resources, a_resourceCount);
	return true;
}
}  // namespace StreamlineDetail

static bool cs_CanReleaseFailedFSRFrame(const sl::ViewportHandle& a_viewport)
{
	const sl::Result discardResult = cs_DiscardFSRFrameGenerationPreparedFrame(a_viewport);
	if (discardResult == sl::Result::eOk || discardResult == sl::Result::eErrorInvalidState)
		return true;
	logger::error("[Streamline] failed to discard a partially accepted FSR-FG frame (result {})",
		static_cast<int>(discardResult));
	return false;
}

namespace StreamlineDetail
{
sl::Result cs_EvaluateFeatureCore(sl::Feature a_feature, const sl::ViewportHandle& a_viewport,
	ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_outputWidth, uint32_t a_outputHeight,
	float a_jitterX, float a_jitterY, ID3D11Resource* a_hudlessColor,
	bool* a_outputReady, bool* a_skipped, const cs_SetOptions& a_options)
{
	if (a_outputReady)
		*a_outputReady = false;
	if (a_skipped)
		*a_skipped = false;
	// The upscalers' evaluate is the post stage's pass wherever that stage runs (the recipe); frame generation's stays in the ring.
	if (RenderGraph::Engine::Native::Active() || (a_feature != sl::kFeatureFSR_G && ORGUpscaling::Get().EvaluatesInStage()))
		return cs_EvaluateFeatureAsPass(a_feature, a_viewport, a_colorIn, a_colorOut, a_depth, a_motionVectors, a_renderWidth, a_renderHeight, a_outputWidth,
			a_outputHeight, a_jitterX, a_jitterY, a_hudlessColor, a_outputReady, a_skipped, a_options);
	// The ring records now, so its options are set now.
	if (a_options) {
		if (const sl::Result optionsRes = a_options(); optionsRes != sl::Result::eOk) {
			logger::error("[Streamline] the options of feature {} viewport {} failed (result {})", static_cast<uint32_t>(a_feature),
				static_cast<uint32_t>(a_viewport), static_cast<int>(optionsRes));
			return optionsRes;
		}
	}

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!dxvk)
		return sl::Result::eErrorNotInitialized;

	sl::FrameToken* token = RenderFrameToken();
	if (!token) {
		if (a_skipped)
			*a_skipped = true;
		return sl::Result::eOk;
	}

	// Pair constants and evaluation once per frame and viewport.
	static uint32_t s_evalFrameByVp[2] = { UINT32_MAX, UINT32_MAX };
	static uint32_t s_constFrameByVp[2] = { UINT32_MAX, UINT32_MAX };
	const uint32_t vpId = a_viewport;
	if (vpId < 2) {
		if (s_evalFrameByVp[vpId] == g_sl.renderFrameId.load(std::memory_order_acquire)) {
			if (a_skipped)
				*a_skipped = true;
			return sl::Result::eOk;
		}
		if (s_constFrameByVp[vpId] != g_sl.renderFrameId.load(std::memory_order_acquire)) {
			sl::Constants consts;
			if (!cs_BuildConstants(consts, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY)) {
				if (a_skipped)
					*a_skipped = true;
				return sl::Result::eOk;
			}
			const sl::Result constantsRes = g_sl.slSetConstants(consts, *token, a_viewport);
			if (constantsRes != sl::Result::eOk) {
				logger::error("[Streamline] slSetConstants failed for viewport {} (result {})",
					vpId, static_cast<int>(constantsRes));
				return constantsRes;
			}
			s_constFrameByVp[vpId] = g_sl.renderFrameId.load(std::memory_order_acquire);
			if (vpId == 0)
				g_viewport0ConstantsFrame.store(s_constFrameByVp[vpId], std::memory_order_release);
		}
	} else {
		sl::Constants consts;
		if (!cs_BuildConstants(consts, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY)) {
			if (a_skipped)
				*a_skipped = true;
			return sl::Result::eOk;
		}
		const sl::Result constantsRes = g_sl.slSetConstants(consts, *token, a_viewport);
		if (constantsRes != sl::Result::eOk)
			return constantsRes;
	}

	// System D3D11: Streamline's D3D11 backend takes the resources as they are and records on the immediate context.
	if (Streamline::GetSingleton()->IsD3D11()) {
		if (!a_colorIn || !a_colorOut || !a_depth || !a_motionVectors)
			return sl::Result::eErrorMissingInputParameter;
		sl::Resource colorInRes{ sl::ResourceType::eTex2d, a_colorIn, 0 };
		sl::Resource colorOutRes{ sl::ResourceType::eTex2d, a_colorOut, 0 };
		sl::Resource depthRes{ sl::ResourceType::eTex2d, a_depth, 0 };
		sl::Resource mvecRes{ sl::ResourceType::eTex2d, a_motionVectors, 0 };
		sl::Extent renderExtent{ 0, 0, a_renderWidth, a_renderHeight };
		sl::Extent outputExtent{ 0, 0, a_outputWidth, a_outputHeight };
		const sl::ResourceTag tags[] = {
			{ &colorInRes, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			{ &colorOutRes, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &outputExtent },
			{ &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			{ &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
		};
		auto* context = globals::d3d::context;
		if (const sl::Result tagRes = g_sl.slSetTagForFrame(*token, a_viewport, tags, static_cast<uint32_t>(std::size(tags)), context);
			tagRes != sl::Result::eOk) {
			logger::error("[Streamline] slSetTagForFrame failed for feature {} viewport {} (result {})", static_cast<uint32_t>(a_feature), vpId,
				static_cast<int>(tagRes));
			return tagRes;
		}
		const sl::BaseStructure* inputs[] = { &a_viewport };
		sl::Result evalRes = g_sl.slEvaluateFeature(a_feature, *token, inputs, static_cast<uint32_t>(std::size(inputs)), context);
		if (evalRes == sl::Result::eWarnOutOfVRAM)
			evalRes = sl::Result::eOk;
		if (evalRes == sl::Result::eOk) {
			if (a_outputReady)
				*a_outputReady = true;
			if (vpId < 2)
				s_evalFrameByVp[vpId] = g_sl.renderFrameId.load(std::memory_order_acquire);
		}
		return evalRes;
	}

	VkDevice vkDevice = dxvk->GetDevice();
	const auto getProcAddr = dxvk->GetDeviceProcAddr();
	auto vkCreateImageView = getProcAddr ? reinterpret_cast<PFN_vkCreateImageView>(getProcAddr(vkDevice, "vkCreateImageView")) : nullptr;
	auto vkDestroyImageView = getProcAddr ? reinterpret_cast<PFN_vkDestroyImageView>(getProcAddr(vkDevice, "vkDestroyImageView")) : nullptr;
	if (!vkCreateImageView || !vkDestroyImageView)
		return sl::Result::eErrorNotInitialized;
	ID3D11Resource* resources[] = {
		a_colorIn, a_colorOut, a_depth, a_motionVectors, a_hudlessColor
	};
	VkImageView views[5] = {};
	sl::SubresourceRange subresources[5]{};
	int nv = 0;
	int nr = 0;
	const auto wrap = [&](ID3D11Resource* a_res, sl::Resource& a_out) -> bool {
		VkImageView v = VK_NULL_HANDLE;
		if (nr >= static_cast<int>(std::size(subresources)))
			return false;
		const bool wrapped = cs_WrapInteropImage(
			dxvk, vkDevice, vkCreateImageView, a_res, a_out, subresources[nr], v);
		if (v != VK_NULL_HANDLE && nv < static_cast<int>(std::size(views)))
			views[nv++] = v;
		if (!wrapped)
			return false;
		++nr;
		return true;
	};

	const bool haveColor = (a_colorIn && a_colorOut);
	const bool haveHudless = (a_hudlessColor != nullptr);
	sl::Resource colorInRes{}, colorOutRes{}, depthRes{}, mvecRes{}, hudlessRes{};
	bool ok = wrap(a_depth, depthRes) &&
	          wrap(a_motionVectors, mvecRes);
	if (ok && haveColor)
		ok = wrap(a_colorIn, colorInRes) &&
		     wrap(a_colorOut, colorOutRes);
	if (ok && haveHudless)
		ok = wrap(a_hudlessColor, hudlessRes);
	if (!ok) {
		cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views, static_cast<uint32_t>(nv),
			resources, static_cast<uint32_t>(std::size(resources)));
		return sl::Result::eErrorMissingInputParameter;
	}

	sl::Extent renderExtent{ 0, 0, a_renderWidth, a_renderHeight };
	sl::Extent outputExtent{ 0, 0, a_outputWidth, a_outputHeight };
	sl::ResourceTag tags[5];
	uint32_t nt = 0;
	if (haveColor) {
		tags[nt++] = sl::ResourceTag{ &colorInRes, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent };
		tags[nt++] = sl::ResourceTag{ &colorOutRes, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &outputExtent };
	}
	// Lifecycles that make no copy: the evaluate reads these in this command buffer, and the hudless stays as it is until the present.
	// Streamline's copies for eOnlyValidNow are never moved out of UNDEFINED on Vulkan.
	tags[nt++] = sl::ResourceTag{ &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent };
	tags[nt++] = sl::ResourceTag{ &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent };
	if (haveHudless)
		tags[nt++] = sl::ResourceTag{ &hudlessRes, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &outputExtent };

	sl::Result evalRes = sl::Result::eErrorNotInitialized;
	// Timed inside the buffer: a D3D11 timer around it would straddle the submission (DXVKInterop.h).
	auto transaction = dxvk->BeginFrameCommandBuffer(
		a_feature == sl::kFeatureFSR_G ? nullptr : "Upscaling::Upscale");
	if (transaction) {
		const VkCommandBuffer cmd = transaction.GetCommandBuffer();
		const sl::Result tagRes = cs_SetTagForFrame(*token, a_viewport, tags, nt, cmd);
		if (tagRes != sl::Result::eOk) {
			logger::error("[Streamline] slSetTagForFrame failed for feature {} viewport {} (result {})",
				static_cast<uint32_t>(a_feature), vpId, static_cast<int>(tagRes));
			const bool canRelease = a_feature != sl::kFeatureFSR_G || cs_CanReleaseFailedFSRFrame(a_viewport);
			if (canRelease)
				cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views,
					static_cast<uint32_t>(nv), resources,
					static_cast<uint32_t>(std::size(resources)));
			return tagRes;
		}

		evalRes = cs_EvaluateFeature(a_feature, *token, a_viewport, cmd);
		if (evalRes != sl::Result::eOk) {
			const bool canRelease = a_feature != sl::kFeatureFSR_G || cs_CanReleaseFailedFSRFrame(a_viewport);
			if (canRelease)
				cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views,
					static_cast<uint32_t>(nv), resources,
					static_cast<uint32_t>(std::size(resources)));
			return evalRes;
		}

		if (haveColor)
			cs_BarrierUpscalerOutput(cmd, colorOutRes);

		if (dxvk->SubmitFrameCommandBuffer(transaction)) {
			dxvk->QueueResourcesForDeferredRelease(
				transaction, resources, static_cast<uint32_t>(std::size(resources)));
			dxvk->QueueViewsForDeferredDelete(transaction, views, static_cast<uint32_t>(nv));
			if (a_outputReady)
				*a_outputReady = true;
			if (vpId < 2)
				s_evalFrameByVp[vpId] = g_sl.renderFrameId.load(std::memory_order_acquire);
		} else {
			if (a_feature == sl::kFeatureFSR_G) {
				if (cs_CanReleaseFailedFSRFrame(a_viewport))
					cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views,
						static_cast<uint32_t>(nv), resources,
						static_cast<uint32_t>(std::size(resources)));
			} else {
				cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views,
					static_cast<uint32_t>(nv), resources,
					static_cast<uint32_t>(std::size(resources)));
			}
			evalRes = sl::Result::eErrorExceptionHandler;
		}
	} else {
		cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views,
			static_cast<uint32_t>(nv), resources,
			static_cast<uint32_t>(std::size(resources)));
		if (a_skipped)
			*a_skipped = true;
		evalRes = sl::Result::eOk;
	}
	return evalRes;
}
}  // namespace StreamlineDetail
