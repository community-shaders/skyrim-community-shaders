#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"

namespace SceneRenderer
{
	inline namespace DrawPipelinesDetail
	{
		// The draw's words name its material row; the view's push words and frame record give the rest.
		std::vector<rhi::LayoutBindingRange> ShadowLayoutRanges()
		{
			const auto index = rhi::LayoutRangeSource::IndirectIndex;
			const auto pixelStage = rhi::ShaderStage::Pixel;
			auto fromShadowFrameRecord = [](rhi::LayoutBindingRange a_range) { return RangeFrom(a_range, 1, kShadowPushFrameRecord); };
			std::vector<rhi::LayoutBindingRange> shadowRanges;
			for (const bool pixel : { false, true }) {
				const auto stage = pixel ? rhi::ShaderStage::Pixel : rhi::ShaderStage::Vertex;
				for (std::uint32_t r = 0; r < kConstantBufferRegisters; ++r) {
					const std::uint32_t b = kBindingShiftB + r;
					if (!pixel && r == 1)
						shadowRanges.push_back(PushedRange(b, stage, 0, kDrawPushMaterialRow));
					else if (r == 0)
						shadowRanges.push_back(PushedRange(b, stage, 1, kShadowPushViewBlock));
					else if (r == kPerFrameVertexRegister)
						shadowRanges.push_back(PushedRange(b, stage, 1, kShadowPushPerFrame));
					else if (r == kSharedDataRegister)
						shadowRanges.push_back(PushedRange(b, stage, 1, kShadowPushSharedData));
					else if (r == kFeatureDataRegister)
						shadowRanges.push_back(PushedRange(b, stage, 1, kShadowPushFeatureData));
					else
						shadowRanges.push_back(PushedRange(b, stage, 1, kShadowPushZeros));
				}
			}
			shadowRanges.push_back(FromMaterialRow(LayoutRange(kBindingShiftT, 1, pixelStage, index, kShadowRowDiffuseOffset)));
			shadowRanges.push_back(fromShadowFrameRecord(LayoutRange(kBindingShiftT + 1, kTextureRegisters - 1, pixelStage, index, offsetof(DrawBindings, textures) + 4)));
			shadowRanges.push_back(fromShadowFrameRecord(LayoutRange(kBindingShiftS, kSamplerRegisters, pixelStage, index, offsetof(DrawBindings, samplers), true)));
			shadowRanges.push_back(fromShadowFrameRecord(LayoutRange(kVertexTextureBinding, kVertexTextureCount, rhi::ShaderStage::Vertex, index,
				offsetof(DrawBindings, textures) + 4 * std::size_t{ kVertexTextureFirst })));
			return shadowRanges;
		}
	}

	void DrawPipelines::PostUsedShadowKeys(std::vector<ShadowPipelineKey> a_keys)
	{
		impl->usedShadowSlot.Post(std::make_unique<std::vector<ShadowPipelineKey>>(std::move(a_keys)));
		WakePipelineLane();
	}

	void DrawPipelines::InitShadowInputs(DXGI_FORMAT a_format, DXGI_FORMAT a_occlusionFormat, RE::BSShader& a_utility)
	{
		auto& input = impl->renderInput;
		if (a_format == DXGI_FORMAT_UNKNOWN || a_occlusionFormat == DXGI_FORMAT_UNKNOWN)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the engine's shadow map or its precipitation map has no declared format");
		if (input.shadowFormat != DXGI_FORMAT_UNKNOWN) {
			if (input.shadowFormat != a_format || input.occlusionFormat != a_occlusionFormat)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the shadow map format changed ({} -> {}); it is fixed for the session",
															   static_cast<int>(input.shadowFormat), static_cast<int>(a_format)));
			return;
		}
		if (!Enabled())
			return;
		input.shadowFormat = a_format;
		input.occlusionFormat = a_occlusionFormat;
		input.utility = &a_utility;
		impl->PostInput();
	}

	DrawPipelines::Impl::PipelineSpec DrawPipelines::Impl::ShadowSpec(const RE::BSShader& a_utility, const ShadowPipelineKey& a_key, const ShadowRasterState& a_state) const
	{
		PipelineSpec spec;
		spec.line = { std::string(kShadowPipelineTag), ShadowManifestIdentity(a_key, a_state) };
		spec.id = fmt::format("dclf.shadow.{:08X}.{:X}.{:016X}.{}", a_key.technique, a_key.rasterFlags, a_key.vertexLayout, a_key.viewState);
		spec.what = fmt::format("{}, format {}", DescribeKey(a_key), static_cast<int>(a_state.depthFormat));
		spec.shader = &a_utility;
		// A window-clip state's casters are clipped at the window entries by their program.
		spec.programs = { ProgramId::Shadow(a_key.technique | (a_state.windowClip ? kShadowWindowCasterTechnique : 0u)) };
		spec.build = [device = device, layout = ShadowLayout(), key = a_key, state = a_state](const ProgramList& a_programs) {
			const auto own = a_programs.front()->ForBuild();
			return BuildShadow(device, layout, key, own, state);
		};
		return spec;
	}

	void DrawPipelines::Impl::TryRequest(const ShadowPipelineKey& a_key)
	{
		auto& s = lane.shadow;
		if (!s.Wants(a_key))
			return;
		// An inexpressible rasterizer state, which ShadowRasterStateId logged.
		if (a_key.viewState == 0) {
			s.entries.try_emplace(a_key).first->second.failed = true;
			++s.failedEntries;
			lane.dirty = true;
			return;
		}
		// The rasterizer state reaches the lane with the inputs, after the render thread registers it.
		const auto* input = lane.input.get();
		if (!input || !input->utility || input->shadowFormat == DXGI_FORMAT_UNKNOWN || !input->shadowStates || a_key.viewState > input->shadowStates->size()) {
			s.blocked.push_back(a_key);
			return;
		}
		Request(s, a_key, ShadowSpec(*input->utility, a_key, (*input->shadowStates)[a_key.viewState - 1]), completions->shadow);
	}

	void DrawPipelines::Impl::AdmitShadow()
	{
		auto& s = lane.shadow;
		AdmitFinished(s, completions->shadow, [&](const ShadowPipelineKey&, Entry& a_entry, LivePipeline a_pipeline) {
			a_entry.setIndex = s.set.Add(std::move(a_pipeline));
			++s.versions.serial;
		});
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildShadow(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, ShadowPipelineKey a_key,
		const ShaderProgram& a_program, ShadowRasterState a_state)
	{
		CheckBindings(a_program[StageRole::Vertex].Reflection(), false);
		CheckBindings(a_program[StageRole::Pixel].Reflection(), true);
		auto built = std::make_shared<Built>();
		// The vertex stage pulls its attributes.
		PipelineDesc desc(a_layout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], a_state.depthFormat);
		desc.raster.rs.cull = (a_key.rasterFlags & kRasterTwoSided) ? rhi::CullMode::None : a_state.cull;
		desc.raster.rs.frontCCW = a_state.frontCCW;
		// Vulkan's default representation matches the engine's D3D11 bias for D16_UNORM and D32_FLOAT, the shadow maps' formats.
		desc.raster.rs.depthBias = a_state.depthBias;
		desc.raster.rs.depthBiasClamp = a_state.depthBiasClamp;
		desc.raster.rs.slopeScaledDepthBias = a_state.slopeScaledDepthBias;
		desc.raster.rs.depthClip = a_state.depthClip;
		desc.depth.ds.depthEnable = true;
		desc.depth.ds.depthWrite = true;
		desc.depth.ds.depthFunc = rhi::CompareOp::Less;
		desc.Create(a_device, built->pipelines[kColorVariant], "shadow");
		built->discards = a_program[StageRole::Pixel].DefersDepth();
		return built;
	}

	std::uint32_t DrawPipelines::ShadowRasterStateId(const D3D11_RASTERIZER_DESC& a_desc, std::uint32_t a_renderMode)
	{
		// The viewport bounds the epoch's pass, so no scissor. Depth clipping off becomes depth clamp, without which setup fails.
		const bool clampable = Enabled();
		if (a_desc.FillMode != D3D11_FILL_SOLID || (!a_desc.DepthClipEnable && !clampable)) {
			if (impl->loggedShadowRasterFailures++ < kMaxLoggedFailures)
				logger::warn("[DCLF] shadow view rasterizer state not expressible (fill {}, depth clip {}; pipelines {}); DCLF has no pipeline for its views",
					static_cast<int>(a_desc.FillMode), a_desc.DepthClipEnable, clampable ? "ready" : "not ready");
			return 0;
		}
		Impl::ShadowRasterState state;
		state.depthClip = a_desc.DepthClipEnable != FALSE;
		state.depthBias = static_cast<float>(a_desc.DepthBias);
		state.depthBiasClamp = a_desc.DepthBiasClamp;
		state.slopeScaledDepthBias = a_desc.SlopeScaledDepthBias;
		state.cull = a_desc.CullMode == D3D11_CULL_NONE ? rhi::CullMode::None : a_desc.CullMode == D3D11_CULL_FRONT ? rhi::CullMode::Front :
		                                                                                                              rhi::CullMode::Back;
		state.frontCCW = a_desc.FrontCounterClockwise != FALSE;
		state.depthFormat = a_renderMode == Draws::kOcclusionRenderMode ? DeclaredTargets::OcclusionMap() : DeclaredTargets::ShadowMap();
		bool added = false;
		const std::uint32_t id = impl->ShadowRasterStateIdOf(state, added);
		if (!added)
			return id;
		logger::info("[DCLF] shadow view rasterizer state {} (mode {:#x}): depth bias {} (clamp {}, slope {}), cull {}, front {}, depth {}, format {}", id, a_renderMode,
			state.depthBias, state.depthBiasClamp, state.slopeScaledDepthBias, static_cast<int>(a_desc.CullMode), a_desc.FrontCounterClockwise ? "CCW" : "CW",
			state.depthClip ? "clipped" : "clamped", static_cast<int>(state.depthFormat));
		// Keys of this id wait in the lane until it arrives with the inputs.
		if (Enabled())
			impl->PostInput();
		return id;
	}

	std::uint32_t DrawPipelines::Impl::ShadowRasterStateIdOf(const ShadowRasterState& a_state, bool& a_added)
	{
		a_added = false;
		for (std::size_t i = 0; i < shadowRasterStates.size(); ++i)
			if (shadowRasterStates[i] == a_state)
				return static_cast<std::uint32_t>(i + 1);
		shadowRasterStates.push_back(a_state);
		renderInput.shadowStates = std::make_shared<const std::vector<ShadowRasterState>>(shadowRasterStates);
		a_added = true;
		return static_cast<std::uint32_t>(shadowRasterStates.size());
	}

	std::uint32_t DrawPipelines::ShadowWindowClipTwin(std::uint32_t a_state)
	{
		if (a_state == 0 || a_state > impl->shadowRasterStates.size())
			return 0;
		Impl::ShadowRasterState state = impl->shadowRasterStates[a_state - 1];
		state.windowClip = true;
		bool added = false;
		const std::uint32_t id = impl->ShadowRasterStateIdOf(state, added);
		if (added) {
			logger::info("[DCLF] shadow view rasterizer state {}: state {} with window-clip casters", id, a_state);
			if (Enabled())
				impl->PostInput();
		}
		return id;
	}

	std::uint32_t DrawPipelines::ShadowTwoSidedTwin(std::uint32_t a_state)
	{
		if (a_state == 0 || a_state > impl->shadowRasterStates.size())
			return 0;
		Impl::ShadowRasterState state = impl->shadowRasterStates[a_state - 1];
		state.twoSidedTwin = true;
		bool added = false;
		const std::uint32_t id = impl->ShadowRasterStateIdOf(state, added);
		if (added)
			logger::info("[DCLF] shadow view rasterizer state {}: state {} without culling", id, a_state);
		return id;
	}

	std::uint32_t DrawPipelines::ShadowRasterStateCount() const
	{
		return static_cast<std::uint32_t>(impl->shadowRasterStates.size());
	}

	ShadowIndirectState GetShadowIndirectState(const PipelineCatalog& a_catalog, DXGI_FORMAT a_shadowFormat)
	{
		const auto& pipelines = DrawPipelines::Get();
		const auto& impl = *pipelines.impl;
		ShadowIndirectState state;
		if (!a_catalog.shadowSetVersion || a_catalog.shadowFormat != a_shadowFormat || !impl.layout || !impl.shadowLayout)
			return state;
		auto version = std::static_pointer_cast<const DrawPipelines::Impl::ShadowSetVersion>(a_catalog.shadowSetVersion);
		state.layout = impl.ShadowLayout();
		state.pipelines = version->handles;
		state.discards = version->discards;
		state.drawSignature = impl.shadowViewDrawSignature->GetHandle();
		state.version = std::move(version);
		state.valid = true;
		return state;
	}

	DirectDrawLayouts GetDirectDrawLayouts()
	{
		const auto& impl = *DrawPipelines::Get().impl;
		DirectDrawLayouts layouts;
		if (impl.zLayout)
			layouts.main = impl.zLayout->GetHandle();
		if (impl.shadowLayout)
			layouts.shadow = impl.shadowLayout->GetHandle();
		return layouts;
	}

	ShadowIndirectState FrameShadowIndirectState()
	{
		const auto* catalog = FrameCatalog();
		return catalog ? GetShadowIndirectState(*catalog, DrawPipelines::Get().ShadowFormat()) : ShadowIndirectState{};
	}

	DXGI_FORMAT DrawPipelines::ShadowFormat() const
	{
		return impl->renderInput.shadowFormat;
	}
}
