// DrawPipelines' public face, the pipeline lane's pass, and the engine states the builds read.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Utils/Zones.h"

#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"

#include "SceneRenderer/Gpu/Pipelines/SpirvReflection.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "RenderGraph/Backend.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"
#include "Utils/Switches.h"

#include <Tracy/Tracy.hpp>

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <string_view>
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "SceneRenderer/Render/Dropped.h"
#include "RenderGraph/Fatal.h"

namespace SceneRenderer
{
	bool DrawPipelines::Impl::ToRHI(D3D11_BLEND a_factor, rhi::BlendFactor& a_out)
	{
		switch (a_factor) {
		case D3D11_BLEND_ONE: a_out = rhi::BlendFactor::One; return true;
		case D3D11_BLEND_ZERO: a_out = rhi::BlendFactor::Zero; return true;
		case D3D11_BLEND_SRC_COLOR: a_out = rhi::BlendFactor::SrcColor; return true;
		case D3D11_BLEND_INV_SRC_COLOR: a_out = rhi::BlendFactor::InvSrcColor; return true;
		case D3D11_BLEND_SRC_ALPHA: a_out = rhi::BlendFactor::SrcAlpha; return true;
		case D3D11_BLEND_INV_SRC_ALPHA: a_out = rhi::BlendFactor::InvSrcAlpha; return true;
		case D3D11_BLEND_DEST_COLOR: a_out = rhi::BlendFactor::DstColor; return true;
		case D3D11_BLEND_INV_DEST_COLOR: a_out = rhi::BlendFactor::InvDstColor; return true;
		case D3D11_BLEND_DEST_ALPHA: a_out = rhi::BlendFactor::DstAlpha; return true;
		case D3D11_BLEND_INV_DEST_ALPHA: a_out = rhi::BlendFactor::InvDstAlpha; return true;
		default: return false;  // SRC_ALPHA_SAT, BLEND_FACTOR and the SRC1 family are not in the RHI
		}
	}

	bool DrawPipelines::Impl::ToRHI(D3D11_BLEND_OP a_op, rhi::BlendOp& a_out)
	{
		switch (a_op) {
		case D3D11_BLEND_OP_ADD: a_out = rhi::BlendOp::Add; return true;
		case D3D11_BLEND_OP_SUBTRACT: a_out = rhi::BlendOp::Sub; return true;
		case D3D11_BLEND_OP_REV_SUBTRACT: a_out = rhi::BlendOp::RevSub; return true;
		case D3D11_BLEND_OP_MIN: a_out = rhi::BlendOp::Min; return true;
		case D3D11_BLEND_OP_MAX: a_out = rhi::BlendOp::Max; return true;
		default: return false;
		}
	}

	DrawPipelines::Impl::EngineState DrawPipelines::Impl::ReadEngineState(std::uint32_t a_stateBits, std::string& a_error)
	{
		EngineState state{};
		const std::uint32_t bias = RasterDepthBiasMode(a_stateBits);
		const std::uint32_t blendMode = RasterBlendMode(a_stateBits);
		const std::uint32_t writeMode = RasterWriteMode(a_stateBits);
		const std::uint32_t alphaToCoverage = (a_stateBits & kRasterAlphaToCoverage) ? 1u : 0u;
		const std::uint32_t extra = (a_stateBits & kRasterBlendExtra) ? 1u : 0u;
		if (bias >= 12 || blendMode >= 7 || writeMode >= 13) {
			a_error = fmt::format("state indices out of range (bias {}, blend {}, write {})", bias, blendMode, writeMode);
			return state;
		}
		// The cull mode comes from the key, and bias is the same across the table's cull modes.
		auto* raster = EngineRasterStates()[0][1][bias][0];
		// DCLF's main-pass draws are G-buffer draws, so take the deferred variant.
		auto* blend = DeferredBlendState(blendMode, alphaToCoverage, writeMode, extra);
		if (!raster || !blend) {
			a_error = fmt::format("no engine state object at bias {} / blend [{}][{}][{}][{}] (the deferred blend states are made on the first deferred pass)",
				bias, blendMode, alphaToCoverage, writeMode, extra);
			return state;
		}
		D3D11_RASTERIZER_DESC rasterDesc{};
		raster->GetDesc(&rasterDesc);
		state.depthBias = static_cast<float>(rasterDesc.DepthBias);
		state.depthBiasClamp = rasterDesc.DepthBiasClamp;
		state.slopeScaledDepthBias = rasterDesc.SlopeScaledDepthBias;
		D3D11_BLEND_DESC blendDesc{};
		blend->GetDesc(&blendDesc);
		state.blend.alphaToCoverage = blendDesc.AlphaToCoverageEnable != FALSE;
		state.blend.independentBlend = true;
		state.blend.numAttachments = 8;
		for (std::uint32_t i = 0; i < 8; ++i) {
			const auto& source = blendDesc.RenderTarget[blendDesc.IndependentBlendEnable ? i : 0];
			auto& target = state.blend.attachments[i];
			target.enable = source.BlendEnable != FALSE;
			target.writeMask = static_cast<rhi::ColorWriteEnable>(source.RenderTargetWriteMask & 0xF);
			if (!ToRHI(source.SrcBlend, target.srcColor) || !ToRHI(source.DestBlend, target.dstColor) || !ToRHI(source.BlendOp, target.colorOp) ||
				!ToRHI(source.SrcBlendAlpha, target.srcAlpha) || !ToRHI(source.DestBlendAlpha, target.dstAlpha) || !ToRHI(source.BlendOpAlpha, target.alphaOp)) {
				a_error = fmt::format("blend [{}][{}][{}][{}] target {} uses a blend factor or op the RHI does not express", blendMode, alphaToCoverage, writeMode, extra, i);
				return state;
			}
		}
		state.valid = true;
		return state;
	}

	bool DrawPipelines::Impl::Initialize()
	{
		if (layout)
			return true;
		if (attempted || !RenderGraphRuntime::Get().IsActive() || !RenderGraphRuntime::Get().Host())
			return false;
		attempted = true;
		device = org::host::Device(*RenderGraphRuntime::Get().Host());
		// On D3D12 every layout is root constants alone and the stages read the rest themselves. Only plain indirect draws exist there.
		d3d12 = ::RenderGraph::Backend::IsD3D12();
		instanceWord = ::RenderGraph::Backend::D3D12InstanceWord();

		// Device-generated commands with pipeline sets draw the GPU path's colour classes. Without them (RDNA2 and older AMD, most Intel)
		// colour uses a counted plain draw per pipeline bucket. Without counted draws every cell draws CPU-driven.
		::IndirectCommandsFeatureInfo indirect{};
		supported = device.QueryFeatureInfo(&indirect.header) == rhi::Result::Ok && (d3d12 ? indirect.countedDraws : indirect.indirectBindings);
		if (!supported) {
			logger::warn("[DCLF] Indirect pipelines unavailable: indirect bindings {}, counted draws {} ({})", indirect.indirectBindings, indirect.countedDraws,
				d3d12 ? "D3D12 needs counted draws" : "Vulkan needs indirect bindings");
			return false;
		}
		if (d3d12)
			logger::info("[DCLF] D3D12: layouts of root constants alone; the pulled stages read their rows and the pass's frame record "
						 "themselves, and only plain indirect draws are recorded");
		deviceGenerated = indirect.pipelineSets && indirect.indexBufferArguments && indirect.maxPipelineSetCount >= kMaxPipelines;
		// CS_ORG_DEVICE_GENERATED=0 (lab only): Vulkan's GPU-assisted validation turns itself off at the first pipeline made for
		// device-generated commands, so it draws colour with plain indirect draws as a device without pipeline sets does.
		if (deviceGenerated && Switches::Off("CS_ORG_DEVICE_GENERATED")) {
			logger::info("[DCLF] Device-generated commands off (CS_ORG_DEVICE_GENERATED=0): the GPU path draws colour with plain indirect draws");
			deviceGenerated = false;
		}
		gpuDriven = indirect.countedDraws;
		if (!gpuDriven)
			logger::warn("[DCLF] Counted indirect draws unavailable (drawIndirectCount): every cell draws CPU-driven");
		else if (!deviceGenerated)
			logger::info("[DCLF] Device-generated commands with pipeline sets unavailable (pipeline sets {}, index buffers {}, up to {} pipelines): "
						 "the GPU path draws colour with plain indirect draws",
				indirect.pipelineSets, indirect.indexBufferArguments, indirect.maxPipelineSetCount);
		// On descriptor buffers BasicRHI pushes only the device's push constant size (128 to 256 B) and spills the rest to memory.
		// The draw's 96 B are declared first so they stay pushed at 128 B. Device-generated commands write only pushed bytes.
		constexpr std::uint32_t kPushBytes = 4 * (kDrawPushWords + kFramePushWords);
		if (deviceGenerated && indirect.constantArgumentBytes && indirect.constantArgumentBytes < 4 * kDrawPushArgumentWords) {
			logger::warn("[DCLF] Device-generated commands unavailable: a draw's Constant argument is {} B, and they may write {} B of push data; "
						 "the GPU path draws colour with plain indirect draws",
				4 * kDrawPushArgumentWords, indirect.constantArgumentBytes);
			deviceGenerated = false;
		}

		rhi::PushConstantRangeDesc drawPush{};
		drawPush.visibility = rhi::ShaderStage::AllGraphics;
		drawPush.num32BitValues = kDrawPushWords;
		drawPush.set = 0;
		drawPush.binding = kRecordAddressBinding;
		rhi::PushConstantRangeDesc pushConstants[2] = { drawPush, {} };
		pushConstants[1].visibility = rhi::ShaderStage::AllGraphics;
		pushConstants[1].num32BitValues = kFramePushWords;
		pushConstants[1].set = 0;
		pushConstants[1].binding = kFramePushBinding;

		// On D3D12 nothing draws with the unpulled builds, and the pulled builds read everything but the pass-wide blocks themselves
		// (FrameSource). Those are one table, register(b<ordinal>, space9).
		const std::vector<rhi::LayoutBindingRange> d3d12Ranges{ FrameBlockRange(FrameSource::kBoundBlockSpace, 0, kFrameBlocks, rhi::ShaderStage::AllGraphics, 0),
			FrameBlockRange(FrameSource::kBoundBlockSpace + 1, 0, kFrameBlocks, rhi::ShaderStage::AllGraphics, 0) };
		const auto mainRanges = d3d12 ? d3d12Ranges : MainLayoutRanges(false);
		const auto zRanges = d3d12 ? d3d12Ranges : MainLayoutRanges(true);
		// No input assembler, since every vertex stage pulls its attributes.
		const rhi::PipelineLayoutDesc desc{ .ranges = rhi::Span<rhi::LayoutBindingRange>{ mainRanges.data(), static_cast<std::uint32_t>(mainRanges.size()) },
			.pushConstants = { pushConstants, 2u }, .staticSamplers = {}, .flags = rhi::PF_None };
		logger::info("[DCLF] main layout: {} ranges, {} frame push words", mainRanges.size(), kFramePushWords);
		if (device.CreatePipelineLayout(desc, layout) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Indirect pipelines unavailable: could not create the indirect draw pipeline layout ({} push data bytes)", kPushBytes);
			return false;
		}
		// The Z-prepass plain draws use the main ranges minus the rows'.
		const rhi::PipelineLayoutDesc zDesc{ .ranges = rhi::Span<rhi::LayoutBindingRange>{ zRanges.data(), static_cast<std::uint32_t>(zRanges.size()) },
			.pushConstants = { pushConstants, 2u }, .staticSamplers = {}, .flags = rhi::PF_None };
		if (device.CreatePipelineLayout(zDesc, zLayout) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Indirect pipelines unavailable: could not create the Z-prepass's pipeline layout ({} push data bytes)", kPushBytes);
			return false;
		}
		// The shadow views' draw words name the material row. The view's words give the rest.
		rhi::PushConstantRangeDesc shadowPush[2] = { drawPush, pushConstants[1] };
		shadowPush[1].num32BitValues = kShadowPushWords;
		const auto shadowRanges = d3d12 ? std::vector<rhi::LayoutBindingRange>{} : ShadowLayoutRanges();
		const rhi::PipelineLayoutDesc shadowDesc{ .ranges = rhi::Span<rhi::LayoutBindingRange>{ shadowRanges.data(), static_cast<std::uint32_t>(shadowRanges.size()) },
			.pushConstants = { shadowPush, 2u }, .staticSamplers = {}, .flags = rhi::PF_None };
		if (device.CreatePipelineLayout(shadowDesc, shadowLayout) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Indirect pipelines unavailable: could not create the shadow views' pipeline layout ({} push data bytes)", 4 * (kDrawPushWords + kShadowPushWords));
			return false;
		}
		return CreateDrawSignatures();
	}

	bool DrawPipelines::Impl::CreateDrawSignatures()
	{
		rhi::IndirectArg draw{};
		draw.kind = rhi::IndirectArgKind::DrawIndexed;
		rhi::CommandSignatureDesc drawDesc{};
		drawDesc.args = { &draw, 1 };
		drawDesc.byteStride = sizeof(DrawSequence);
		// D3D12's SV_InstanceID does not count the first instance. Below Shader Model 6.8 each plain draw also writes it into a push word
		// the pulled stages add. With 6.8 the stages add SV_StartInstanceLocation, and the signatures are Vulkan's.
		rhi::IndirectArg instanceDraw[2]{};
		instanceDraw[0].kind = rhi::IndirectArgKind::Constant;
		instanceDraw[0].u.rootConstants = { 0, kDrawPushInstance, 1 };
		instanceDraw[1].kind = rhi::IndirectArgKind::DrawIndexed;
		rhi::CommandSignatureDesc refractionDrawDesc = drawDesc;
		if (instanceWord)
			refractionDrawDesc.args = { instanceDraw, 2 };
		if (device.CreateCommandSignature(refractionDrawDesc, ShadowLayout(), shadowDrawSignature) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Could not create the refraction's draw signature");
			return false;
		}
		// A shadow view's draw is its first instance, then its arguments. The instance word signature reads both, else only the arguments.
		rhi::CommandSignatureDesc shadowViewDrawDesc = drawDesc;
		shadowViewDrawDesc.byteStride = Draws::kShadowDrawBytes;
		if (instanceWord)
			shadowViewDrawDesc.args = { instanceDraw, 2 };
		if (device.CreateCommandSignature(shadowViewDrawDesc, ShadowLayout(), shadowViewDrawSignature) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Could not create the shadow views' draw signature");
			return false;
		}
		rhi::CommandSignatureDesc zDrawDesc = drawDesc;
		if (instanceWord)
			zDrawDesc.args = { instanceDraw, 2 };
		if (device.CreateCommandSignature(zDrawDesc, zLayout->GetHandle(), zDrawSignature) != rhi::Result::Ok) {
			supported = false;
			logger::error("[DCLF] Could not create the Z-prepass's draw signature");
			return false;
		}
		// Every draw family slot's signature, because this may run before InstallFeatures resolves them.
		rhi::IndirectArg familyDraw{};
		familyDraw.kind = rhi::IndirectArgKind::Draw;
		rhi::CommandSignatureDesc familyDesc{};
		familyDesc.args = { &familyDraw, 1 };
		familyDesc.byteStride = 4 * sizeof(std::uint32_t);
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			if (device.CreateCommandSignature(familyDesc, zLayout->GetHandle(), familySignatures[f]) != rhi::Result::Ok) {
				const auto& family = Extensions::DrawFamilies()[f];
				logger::warn("[DCLF] Could not create {}'s draw signature; {}", family.taken ? std::string_view(family.label) : std::string_view("a draw family"),
					family.taken ? std::string_view(family.nativeNote) : std::string_view(fmt::format("it {}", LeftOutPhrase(false))));
			}
		// The first instance word, then the draw. The instance word signature writes the word into kDrawPushInstance, else the draw
		// starts past it.
		rhi::IndirectArg instanceFamilyDraw[2]{};
		instanceFamilyDraw[0].kind = rhi::IndirectArgKind::Constant;
		instanceFamilyDraw[0].u.rootConstants = { 0, kDrawPushInstance, 1 };
		instanceFamilyDraw[1].kind = rhi::IndirectArgKind::Draw;
		rhi::CommandSignatureDesc instanceFamilyDesc = familyDesc;
		instanceFamilyDesc.byteStride = 5 * sizeof(std::uint32_t);
		if (instanceWord)
			instanceFamilyDesc.args = { instanceFamilyDraw, 2 };
		if (device.CreateCommandSignature(instanceFamilyDesc, zLayout->GetHandle(), familyInstanceWordSignature) != rhi::Result::Ok)
			logger::warn("[DCLF] Could not create the draw families' first instance word signature; the families that draw with it {}", LeftOutPhrase(true));
		rhi::IndirectArg indexedFamilyDraw{};
		indexedFamilyDraw.kind = rhi::IndirectArgKind::DrawIndexed;
		rhi::IndirectArg instanceIndexedFamilyDraw[2]{ instanceFamilyDraw[0], indexedFamilyDraw };
		rhi::CommandSignatureDesc instanceIndexedFamilyDesc{};
		instanceIndexedFamilyDesc.args = { &indexedFamilyDraw, 1 };
		instanceIndexedFamilyDesc.byteStride = 6 * sizeof(std::uint32_t);
		if (instanceWord)
			instanceIndexedFamilyDesc.args = { instanceIndexedFamilyDraw, 2 };
		if (device.CreateCommandSignature(instanceIndexedFamilyDesc, zLayout->GetHandle(), familyInstanceWordIndexedSignature) != rhi::Result::Ok)
			logger::warn("[DCLF] Could not create the draw families' indexed first instance word signature; the families that draw with it {}", LeftOutPhrase(true));
		return true;
	}

	DrawPipelines::DrawPipelines() :
		impl(std::make_unique<Impl>())
	{
		// Set once this is whole. A pass that runs meanwhile waits for Get's construction.
		SetPipelineLaneDrain(&Impl::DrainLaneThunk);
	}

	DrawPipelines::~DrawPipelines() = default;

	DrawPipelines& DrawPipelines::Get()
	{
		static DrawPipelines pipelines;
		return pipelines;
	}

	bool DrawPipelines::Enabled() const
	{
		return impl->Initialize() && impl->supported;
	}

	bool DrawPipelines::DeviceGenerated() const
	{
		return Enabled() && impl->deviceGenerated;
	}

	bool DrawPipelines::GpuDriven() const
	{
		return Enabled() && impl->gpuDriven;
	}

	bool DrawPipelines::IndirectBindable() const
	{
		return impl->deviceGenerated;
	}

	void DrawPipelines::InitTargetFormats(const TargetFormats& a_formats)
	{
		auto describe = [](const TargetFormats& a_formats) {
			std::string text;
			for (std::uint32_t i = 0; i < a_formats.colorCount; ++i)
				text += fmt::format("{} ", static_cast<int>(a_formats.colors[i]));
			return text + fmt::format("depth {}", static_cast<int>(a_formats.depth));
		};
		if (a_formats.colorCount == 0 || a_formats.depth == DXGI_FORMAT_UNKNOWN)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the main pass's declared target formats are incomplete ({})", describe(a_formats)));
		// D3D11 mode runs CS's setup again after a resize. The formats are the same then, so that call does nothing.
		if (HasTargetFormats()) {
			if (!(a_formats == targets))
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the main pass's target formats changed ({} -> {}); they are fixed for the session",
					describe(targets), describe(a_formats)));
			return;
		}
		targets = a_formats;
		impl->targetsKnown.store(true, std::memory_order_release);
		logger::info("[DCLF] Main pass target formats: {}", describe(targets));
		if (Enabled())
			impl->PostInput(*this);
	}

	std::shared_ptr<const PipelineCatalog> DrawPipelines::TakeCatalog()
	{
		return std::shared_ptr<const PipelineCatalog>(impl->catalogSlot.Take());
	}

	DrawPipelines::Stats DrawPipelines::GetStats() const
	{
		Stats result = stats;
		const auto& counters = impl->lane.counters;
		result.requested = counters.requested.load(std::memory_order_relaxed);
		result.ready = counters.ready.load(std::memory_order_relaxed);
		result.failed = counters.failed.load(std::memory_order_relaxed);
		result.zPipelines = counters.zPipelines.load(std::memory_order_relaxed);
		result.zDepthOnly = counters.zDepthOnly.load(std::memory_order_relaxed);
		result.stateClasses = impl->lane.stateClasses.load(std::memory_order_relaxed);
		result.largestClass = impl->lane.largestClass.load(std::memory_order_relaxed);
		result.classParityChecks = impl->lane.classParityChecks.load(std::memory_order_relaxed);
		result.classParityMismatches = impl->lane.classParityMismatches.load(std::memory_order_relaxed);
		result.setPublishes = counters.setPublishes.load(std::memory_order_relaxed);
		result.setWaits = counters.setWaits.load(std::memory_order_relaxed);
		for (std::size_t f = 0; f < Extensions::kProgramFamilies; ++f) {
			const auto& programCounters = impl->lane.programFamilyCounters[f];
			result.families[f] = { programCounters.requested.load(std::memory_order_relaxed), programCounters.ready.load(std::memory_order_relaxed),
				programCounters.failed.load(std::memory_order_relaxed) };
		}
		const auto& shadowCounters = impl->lane.shadow.counters;
		result.shadowRequested = shadowCounters.requested.load(std::memory_order_relaxed);
		result.shadowReady = shadowCounters.ready.load(std::memory_order_relaxed);
		result.shadowFailed = shadowCounters.failed.load(std::memory_order_relaxed);
		result.buildsInFlight = Impl::buildsInFlight.load(std::memory_order_relaxed);
		result.shadowSetPublishes = shadowCounters.setPublishes.load(std::memory_order_relaxed);
		result.shadowSetWaits = shadowCounters.setWaits.load(std::memory_order_relaxed);
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f) {
			const auto& family = Extensions::DrawFamilies()[f];
			const auto& familyCounters = impl->lane.families[f].counters;
			auto& out = result.drawFamilies[f];
			out.label = family.taken ? family.label.c_str() : nullptr;
			out.requested = familyCounters.requested.load(std::memory_order_relaxed);
			out.ready = familyCounters.ready.load(std::memory_order_relaxed);
			out.failed = familyCounters.failed.load(std::memory_order_relaxed);
		}
		const auto& forwardCounters = impl->lane.forward.counters;
		result.forwardRequested = forwardCounters.requested.load(std::memory_order_relaxed);
		result.forwardReady = forwardCounters.ready.load(std::memory_order_relaxed);
		result.forwardFailed = forwardCounters.failed.load(std::memory_order_relaxed);
		const auto& residency = impl->lane.residency;
		result.resident = residency.resident.load(std::memory_order_relaxed);
		result.released = residency.released.load(std::memory_order_relaxed);
		result.dropped = residency.dropped.load(std::memory_order_relaxed);
		result.recreated = residency.recreated.load(std::memory_order_relaxed);
		result.keysReleasedThrice = impl->lane.keysReleasedThrice.load(std::memory_order_relaxed);
		result.mostReleases = impl->lane.mostReleases.load(std::memory_order_relaxed);
		result.waits = residency.waits.load(std::memory_order_relaxed);
		result.waitsOver1 = residency.waitsOver1.load(std::memory_order_relaxed);
		result.waitsOver2 = residency.waitsOver2.load(std::memory_order_relaxed);
		result.waitsOver4 = residency.waitsOver4.load(std::memory_order_relaxed);
		result.waitMeanMs = result.waits ? static_cast<double>(residency.waitMicros.load(std::memory_order_relaxed)) / 1000.0 / result.waits : 0.0;
		result.waitLongestMs = static_cast<double>(residency.longestWaitMicros.load(std::memory_order_relaxed)) / 1000.0;
		return result;
	}

	void DrawPipelines::Impl::DrainLaneThunk()
	{
		DrawPipelines::Get().impl->DrainLane();
	}

	void DrawPipelines::Impl::DrainLane()
	{
		DCLF_ZONE("CS.DCLF.PipelineLane");
		auto& l = lane;
		auto& s = l.shadow;
		auto& f = l.forward;
		// The main targets and the shadow format are set once at setup. New forward targets restart the forward pipelines.
		bool inputsChanged = false;
		if (auto input = inputSlot.Take()) {
			for (std::size_t v = 0; l.input && v < Extensions::kViewSets; ++v)
				if (l.input->viewTargets[v].colour != DXGI_FORMAT_UNKNOWN && !(l.input->viewTargets[v] == input->viewTargets[v])) {
					RecreateForward(l.input->viewTargets[v], input->viewTargets[v]);
					break;
				}
			if (l.input && (l.input->refractionFormat != input->refractionFormat || l.input->refractionWriteMask != input->refractionWriteMask))
				l.refraction.Reset();
			l.input = std::shared_ptr<const FrameInput>(std::move(input));
			inputsChanged = true;
			l.dirty = true;  // the catalog names the shadow format and the forward targets
		}
		inputsChanged = TakeDrawFamilySources() || inputsChanged;
		TakeUsedKeys();
		TakeWarmRequests();
		TakeCodeRequests();
		completions->shadowRequests.Drain([&](ShadowRequest&& a_request) {
			precompile.startupOnlyShadow.erase(a_request.viewKey);
			if (s.asked.try_emplace(a_request.viewKey, a_request).second) {
				TryRequestShadow(a_request.viewKey);
			} else {
				PromoteExpandedShadow(a_request.viewKey);
				PromoteBackgroundShadow(a_request.viewKey);
			}
		});
		completions->forwardRequests.Drain([&](ForwardPipelineKey&& a_key) {
			precompile.startupOnlyForward.erase(a_key);
			if (f.asked.insert(a_key).second)
				TryRequestForward(a_key);
		});
		TakeFamilyRequests();
		if (completions->refractionRequest.exchange(false, std::memory_order_acq_rel)) {
			l.refraction.asked = true;
			precompile.refractionStartupOnly = false;
		}
		// A shader reload began, so keys parked on a program and failed keys are requested again.
		if (ShaderPrograms::Get().FollowSources()) {
			RetryAfterSourcesMoved();
			inputsChanged = true;
		}
		if (inputsChanged) {
			ValidateRecordedStates();
			l.RetryBlocked([&](const auto& a_key) { TryRequest(a_key); });
			s.RetryBlocked([&](const auto& a_key) { TryRequestShadow(a_key); });
			f.RetryBlocked([&](const auto& a_key) { TryRequestForward(a_key); });
		}
		// The startup pipeline step's keys, once posted. Before the program loop, so a cached program builds in this pass.
		TakePrecompileJob();
		RebuildContradicted();
		// Tried every pass. Cheap once requested, built or failed.
		TryRequestFamilies();
		TryRequestRefraction();
		// Loop until none, because a fully cached program finishes with no completion to wake the lane.
		auto& finished = l.finishedPrograms;
		for (;;) {
			finished.Clear();
			ShaderPrograms::Get().UpdateLane(finished);
			if (finished.Empty())
				break;
			// Family program ids are distinct from Lighting ones, so their keys share the map.
			for (const auto& ids : finished.families)
				finished.lighting.insert(finished.lighting.end(), ids.begin(), ids.end());
			for (const std::uint64_t id : finished.lighting)
				l.RetryProgram(id, [&](const auto& a_key) { TryRequest(a_key); });
			for (const std::uint32_t technique : finished.shadow)
				s.RetryProgram(technique, [&](const auto& a_key) { TryRequestShadow(a_key); });
			for (const std::uint64_t id : finished.forward)
				f.RetryProgram(id, [&](const auto& a_key) { TryRequestForward(a_key); });
			RetryFamilyPrograms(finished);
			if (!finished.shadow.empty())
				TryRequestRefraction();
		}
		// Adopt reload swaps before this pass's admissions publish the sets.
		AdoptLivePipelines();
		AdmitLane();
		AdmitShadow();
		AdmitFamiliesAndForward();
		l.RetryRefused([&](const auto& a_key) { TryRequest(a_key); });
		s.RetryRefused([&](const auto& a_key) { TryRequestShadow(a_key); });
		UpdatePrecompile();
		if (l.dirty)
			PublishCatalog();
	}

	void DrawPipelines::Impl::RetryAfterSourcesMoved()
	{
		auto& l = lane;
		// Parked and failed keys are marked blocked so RetryBlocked requests each again from the current files.
		const auto unpark = [](auto& a_family) {
			std::size_t retried = 0;
			for (auto& [id, keys] : std::exchange(a_family.programWaiters, {})) {
				a_family.blocked.insert(a_family.blocked.end(), keys.begin(), keys.end());
				retried += keys.size();
			}
			std::vector<std::remove_cvref_t<decltype(a_family.entries.begin()->first)>> failed;
			for (const auto& [key, entry] : a_family.entries)
				if (entry.failed)
					failed.push_back(key);
			for (const auto& key : failed)
				a_family.entries.erase(key);
			a_family.failedEntries = 0;
			a_family.blocked.insert(a_family.blocked.end(), failed.begin(), failed.end());
			return retried + failed.size();
		};
		const std::size_t main = unpark(l), shadow = unpark(l.shadow), forward = unpark(l.forward);
		// What failed for good is forgotten.
		for (auto& t : l.families)
			if (t.failed && !t.built)
				t.failed = t.programFailed = t.requested = false;
		if (l.refraction.failed && !l.refraction.built)
			l.refraction.failed = l.refraction.programFailed = l.refraction.requested = false;
		if (main || shadow || forward)
			logger::info("[DCLF] pipeline lane: the shader sources moved; {} main, {} shadow and {} forward keys waiting on a program or failed are requested again",
				main, shadow, forward);
		l.dirty = true;
	}

	void DrawPipelines::Impl::AdoptLivePipelines()
	{
		auto& l = lane;
		const auto* registry = RenderGraphRuntime::PipelineRegistry();
		const std::uint64_t registryGeneration = registry ? registry->Generation() : 0;
		if (registryGeneration == l.registryGeneration)
			return;
		l.registryGeneration = registryGeneration;
		const auto swapped = [](const std::shared_ptr<org::services::LivePipelineSlot>& a_slot, const org::services::PipelinePayload& a_payload) {
			return a_slot && a_slot->Current()->payload != a_payload;
		};
		// Reload the main set's payloads, then rebuild its Z groups and state classes, since a new pipeline may now defer depth or share a depth pipeline.
		std::uint32_t main = 0, shadow = 0, others = 0;
		for (std::size_t i = 0; i < l.setSlots.size(); ++i) {
			if (!swapped(l.setSlots[i], l.setPipelines[i]))
				continue;
			l.setPipelines[i] = l.setSlots[i]->Load();
			const auto* built = static_cast<const Built*>(l.setPipelines[i].get());
			l.usage[i] = built->usage;
			l.constantTables[i] = built->tables;
			++main;
		}
		if (main) {
			ReindexMainSet();
			// Every version starts over. A version a recording still holds keeps its pipelines until it lets go.
			l.versions.Retire();
		}
		auto& s = l.shadow;
		for (std::size_t i = 0; i < s.setSlots.size(); ++i) {
			if (!swapped(s.setSlots[i], s.setPipelines[i]))
				continue;
			s.setPipelines[i] = s.setSlots[i]->Load();
			s.discards[i] = static_cast<const Built*>(s.setPipelines[i].get())->discards ? 1 : 0;
			++shadow;
		}
		if (shadow)
			s.versions.Retire();
		// Pipelines in no set. Replaced ones are kept for the process.
		const auto adopt = [&](std::shared_ptr<org::services::LivePipelineSlot>& a_slot, org::services::PipelinePayload& a_built,
							   std::vector<org::services::PipelinePayload>& a_retired) {
			if (!swapped(a_slot, a_built))
				return;
			a_retired.push_back(std::move(a_built));
			a_built = a_slot->Load();
			++others;
		};
		for (auto& [key, entry] : l.forward.entries)
			adopt(entry.slot, entry.built, l.forward.retired);
		for (auto& t : l.families)
			adopt(t.slot, t.built, t.retired);
		adopt(l.refraction.slot, l.refraction.built, l.refraction.retired);
		if (!main && !shadow && !others)
			return;
		l.dirty = true;
		logger::info("[DCLF] pipeline lane: registry generation {}: {} main, {} shadow and {} forward, draw family and refraction pipelines swapped in; the "
					 "catalog is published again with them",
			registryGeneration, main, shadow, others);
	}

	void DrawPipelines::Impl::PublishCatalog()
	{
		auto& l = lane;
		auto catalog = std::make_unique<PipelineCatalog>();
		catalog->entries.reserve(l.entries.size());
		for (const auto& [key, entry] : l.entries) {
			PipelineCatalog::Entry out;
			out.failed = entry.failed;
			if (entry.index != kNotReady) {
				out.setIndex = entry.index;
				out.usage = l.usage[entry.index];
				out.tables = l.constantTables[entry.index];
			}
			catalog->entries.emplace(key, out);
		}
		catalog->generation = l.generation;
		catalog->revision = ++l.revision;
		// An index is handed out only once a published version holds its pipeline, and a released key leaves the entries, so this
		// covers every index the entries name.
		catalog->setVersion = l.versions.published.Load();
		const auto& s = l.shadow;
		catalog->shadowEntries.reserve(s.entries.size());
		for (const auto& [key, entry] : s.entries) {
			PipelineCatalog::ShadowEntry out;
			out.failed = entry.failed;
			out.setIndex = entry.index != kNotReady ? entry.index : PipelineCatalog::kNone;
			catalog->shadowEntries.emplace(key, out);
		}
		catalog->shadowGeneration = s.generation;
		catalog->shadowFormat = l.input ? l.input->shadowFormat : DXGI_FORMAT_UNKNOWN;
		catalog->shadowSetVersion = s.versions.published.Load();
		for (std::size_t d = 0; d < kDrawFamilyLanes; ++d)
			catalog->families[d] = { l.families[d].built, l.families[d].failed };
		catalog->refraction.pipeline = l.refraction.built;
		catalog->refraction.format = l.refraction.built ? l.refraction.format : DXGI_FORMAT_UNKNOWN;
		catalog->refraction.failed = l.refraction.failed;
		const auto& f = l.forward;
		catalog->forwardEntries.reserve(f.entries.size());
		for (const auto& [key, entry] : f.entries) {
			PipelineCatalog::ForwardEntry out;
			out.pipeline = entry.built;
			out.program = entry.requested;
			out.failed = entry.failed;
			catalog->forwardEntries.emplace(key, out);
		}
		catalog->viewTargets = l.input ? l.input->viewTargets : decltype(catalog->viewTargets){};
		catalogSlot.Post(std::move(catalog));
		WakeScenePass(SceneWake::Catalog);
		l.dirty = false;
	}

	void DrawPipelines::CaptureEngineStates()
	{
		if (!Enabled())
			return;
		// Read now if inside the deferred pass, otherwise kept for a later one.
		impl->completions->stateRequests.Drain([&](std::uint32_t&& a_bits) { impl->pendingStateBits.push_back(a_bits); });
		bool changed = false;
		auto& input = impl->renderInput;
		if (!input.frontCCW)
			if (const auto frontCCW = impl->EngineFrontCCW()) {
				input.frontCCW = frontCCW;
				changed = true;
			}
		if (auto* lighting = EngineShaders::Lighting(); lighting != input.lighting) {
			input.lighting = lighting;
			changed = true;
		}
		for (std::size_t f = 0; f < Extensions::kProgramFamilies; ++f) {
			const auto& family = Extensions::ProgramFamilies()[f];
			if (const void* source = family.taken ? family.contribution.programSource() : nullptr; source != input.familySource[f]) {
				input.familySource[f] = source;
				changed = true;
			}
		}
		// The deferred blend states exist only from the first deferred pass. Reading before would record a state as unreadable for good.
		if (DeferredBlendState(0, 0, 10, 0)) {
			auto read = [&](std::uint32_t a_bits, bool a_opaque) {
				if (impl->engineStates.contains(a_bits))
					return;
				std::string error;
				auto state = impl->ReadEngineState(a_bits, error);
				if (a_opaque) {
					const std::uint32_t writeMode = RasterWriteMode(a_bits);
					if (!state.valid && impl->loggedStateFailures++ < kMaxLoggedFailures)
						logger::warn("[DCLF] opaque write mode {} state cannot be read: {}; its objects {}", writeMode, error, LeftOutPhrase(true));
					if (!state.valid)
						NoteDropped("pipelines", "an opaque write mode's state cannot be read", fmt::format("opaque write mode {}", writeMode));
					else if (state.valid)
						logger::info("[DCLF] opaque write mode {}: rt0 mask {:X}, rt1 mask {:X}", writeMode, static_cast<unsigned>(state.blend.attachments[0].writeMask),
							static_cast<unsigned>(state.blend.attachments[1].writeMask));
				} else if (!state.valid && impl->loggedStateFailures++ < kMaxLoggedFailures) {
					logger::warn("[DCLF] pipeline state {:05X} cannot be built: {}; its objects {}", a_bits, error, LeftOutPhrase(true));
					NoteDropped("pipelines", "a pipeline state cannot be built", fmt::format("pipeline state {:05X}", a_bits));
				} else if (state.valid) {
					logger::info("[DCLF] pipeline state {:05X}: depth bias {} (clamp {}, slope {}), blend rt0 {} mask {:X}, rt1 {} mask {:X}",
						a_bits, state.depthBias, state.depthBiasClamp, state.slopeScaledDepthBias, state.blend.attachments[0].enable ? "on" : "off",
						static_cast<unsigned>(state.blend.attachments[0].writeMask), state.blend.attachments[1].enable ? "on" : "off",
						static_cast<unsigned>(state.blend.attachments[1].writeMask));
				}
				impl->engineStates.emplace(a_bits, state);
				changed = true;
			};
			// The opaque write modes first, unasked, then what the lane asked for.
			for (const std::uint32_t writeMode : { Impl::kOpaqueWriteMode, Impl::kAlphaTestedWriteMode })
				read(writeMode << kRasterWriteModeShift, true);
			for (const std::uint32_t bits : std::exchange(impl->pendingStateBits, {}))
				read(bits, false);  // the opaque modes are read above
		}
		if (changed)
			input.states = std::make_shared<const decltype(impl->engineStates)>(impl->engineStates);
		changed = impl->CaptureDeferredInputs() || changed;
		if (changed)
			impl->PostInput(*this);
	}

	DrawPipelines::Impl::DeferredEngineState DrawPipelines::Impl::ReadDeferredState(const Api::DeferredRangeState& a_state, std::string& a_error)
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		DeferredEngineState out;
		auto* blendObject = ForwardBlendState(a_state.blendMode, a_state.alphaToCoverage, a_state.writeMode, a_state.blendExtra);
		auto* depthObject = Pipeline::EngineDepthStencilState(a_state.depthMode, a_state.stencilMode);
		const auto blend = blendObject ? Pipeline::FindBlend(blendObject) : nullptr;
		const auto depth = depthObject ? Pipeline::FindDepthStencil(depthObject) : nullptr;
		if (!blend || !depth) {
			a_error = fmt::format("no engine {} state object", !blend ? "blend" : "depth-stencil");
			return out;
		}
		if (!blend->error.empty() || blend->dualSource) {
			a_error = blend->error.empty() ? std::string("its blend reads a second source") : blend->error;
			return out;
		}
		// The mode index is the registration's arithmetic, so the engine's own mask confirms it.
		if (a_state.stencilWriteMask && (!depth->d3d.StencilEnable || depth->d3d.StencilWriteMask != a_state.stencilWriteMask)) {
			a_error = fmt::format("its stencil write mask is {:#x}, not {:#x}", depth->d3d.StencilEnable ? depth->d3d.StencilWriteMask : 0, a_state.stencilWriteMask);
			return out;
		}
		out.blend = blend->rhi;
		out.depthStencil = depth->rhi;
		out.valid = true;
		return out;
	}

	bool DrawPipelines::Impl::CaptureDeferredInputs()
	{
		bool changed = false;
		completions->deferredStateRequests.Drain([&](std::uint64_t&& a_packed) { pendingDeferredStates.push_back(a_packed); });
		// The engine's own blend table is kept once Community Shaders' deferred pass first ran. Until then the states wait.
		if (!pendingDeferredStates.empty() && ForwardBlendState(0, 0, 1, 0)) {
			for (const std::uint64_t packed : std::exchange(pendingDeferredStates, {})) {
				if (deferredEngineStates.contains(packed))
					continue;
				const auto wanted = UnpackDeferredState(packed);
				std::string error;
				const auto state = ReadDeferredState(wanted, error);
				if (!state.valid && loggedStateFailures++ < kMaxLoggedFailures)
					logger::warn("[DCLF] deferred range state (blend [{}][{}][{}][{}], depth {}, stencil {}) cannot be built: {}; its keys' objects {}", wanted.blendMode,
						wanted.alphaToCoverage, wanted.writeMode, wanted.blendExtra, wanted.depthMode, wanted.stencilMode, error, LeftOutPhrase(true));
				if (!state.valid)
					NoteDropped("pipelines", "a deferred range state cannot be built", fmt::format("deferred range state {:X}", packed));
				else if (state.valid)
					logger::info("[DCLF] deferred range state (blend [{}][{}][{}][{}], depth {}, stencil {}): rt0 mask {:X}, rt1 mask {:X}, depth test {} write {} func {}, stencil {}",
						wanted.blendMode, wanted.alphaToCoverage, wanted.writeMode, wanted.blendExtra, wanted.depthMode, wanted.stencilMode,
						static_cast<unsigned>(state.blend.attachments[0].writeMask), static_cast<unsigned>(state.blend.attachments[1].writeMask), state.depthStencil.depthEnable,
						state.depthStencil.depthWrite, magic_enum::enum_name(state.depthStencil.depthFunc), state.depthStencil.stencilEnable ? "on" : "off");
				deferredEngineStates.emplace(packed, state);
				changed = true;
			}
		}
		// Each range's target formats, read until every target has one. They are the engine's targets, made once. Set 0's stand for all.
		for (std::size_t r = 0; r < Extensions::kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			auto& rangeTargets = renderInput.deferredTargets[r];
			if (!entry.taken || rangeTargets.read)
				continue;
			DeferredTargets read{};
			bool formats = true;
			for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets && formats; ++i) {
				const auto target = entry.contribution.target(0, i);
				if (!target)
					break;
				read.formats[i] = target.Format();
				formats = read.formats[i] != rhi::Format::Unknown;
				read.count = i + 1;
			}
			if (!formats || !read.count)
				continue;
			// The other target sets draw with set 0's pipelines, so they must match it. A set that does not keeps the range's keys native.
			bool sameSets = true;
			for (std::uint32_t v = 1; v < entry.contribution.variants && sameSets; ++v)
				for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets && sameSets; ++i) {
					const auto target = entry.contribution.target(v, i);
					const auto format = target ? target.Format() : rhi::Format::Unknown;
					sameSets = i < read.count ? format == read.formats[i] : !target;
				}
			if (!sameSets) {
				static std::array<bool, Extensions::kDeferredRanges> mismatchLogged{};
				if (!std::exchange(mismatchLogged[r], true))
					logger::warn("[DCLF] deferred range {}: a target set's formats differ from set 0's (or are not known yet); its keys' objects {}", entry.name,
						LeftOutPhrase(true));
				continue;
			}
			read.read = true;
			rangeTargets = read;
			changed = true;
		}
		if (changed)
			renderInput.deferredStates = std::make_shared<const decltype(deferredEngineStates)>(deferredEngineStates);
		return changed;
	}
}
