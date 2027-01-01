#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"

namespace SceneRenderer
{
	void DrawPipelines::SetRefractionInputs(DXGI_FORMAT a_format, std::uint8_t a_writeMask)
	{
		auto& input = impl->renderInput;
		if ((input.refractionFormat == a_format && input.refractionWriteMask == a_writeMask) || !Enabled())
			return;
		input.refractionFormat = a_format;
		input.refractionWriteMask = a_writeMask;
		impl->PostInput();
	}

	void DrawPipelines::PostUsedForwardKeys(Api::ViewSetId a_view, bool a_faces, std::vector<ForwardPipelineKey> a_keys)
	{
		impl->usedForwardSlots[2 * std::size_t(a_view.index) + (a_faces ? 1 : 0)].Post(std::make_unique<std::vector<ForwardPipelineKey>>(std::move(a_keys)));
		WakePipelineLane();
	}

	void DrawPipelines::SetViewForwardTargets(Api::ViewSetId a_view, const ForwardTargets& a_targets)
	{
		auto& input = impl->renderInput;
		auto& viewTargets = input.viewTargets[a_view.index];
		if (a_targets.colour == DXGI_FORMAT_UNKNOWN || a_targets.depth == DXGI_FORMAT_UNKNOWN || viewTargets == a_targets || !Enabled())
			return;
		if (viewTargets.colour != DXGI_FORMAT_UNKNOWN)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the forward targets of view set {} changed (colour {} depth {} -> colour {} depth {}); they are fixed for the session",
														   a_view.index, static_cast<int>(viewTargets.colour), static_cast<int>(viewTargets.depth), static_cast<int>(a_targets.colour),
														   static_cast<int>(a_targets.depth)));
		viewTargets = a_targets;
		impl->PostInput();
	}

	DrawPipelines::Impl::PipelineSpec DrawPipelines::Impl::RefractionSpec(const RE::BSShader& a_utility, const OwnKey& a_key, DXGI_FORMAT a_depthFormat, bool a_frontCCW) const
	{
		const bool lines = a_key.which != 0;
		PipelineSpec spec;
		// Line lists' is not listed.
		if (!lines)
			spec.line = { std::string(kRefractionPipelineTag), RefractionManifestIdentity(a_key.format, a_depthFormat, static_cast<std::uint8_t>(a_key.writeMask), a_frontCCW) };
		spec.id = lines ? "dclf.refraction.lines" : "dclf.refraction";
		spec.what = fmt::format("refraction{}, normals format {}, depth format {}, write mask {:X}", lines ? " of line lists" : "", static_cast<int>(a_key.format),
			static_cast<int>(a_depthFormat), a_key.writeMask);
		spec.shader = &a_utility;
		spec.programs = { ProgramId::Shadow(kRefractionTechnique) };
		spec.build = [device = device, layout = ShadowLayout(), format = a_key.format, a_depthFormat, writeMask = static_cast<std::uint8_t>(a_key.writeMask), a_frontCCW,
						 lines](const ProgramList& a_programs) {
			const auto own = a_programs.front()->ForBuild();
			return BuildRefraction(device, layout, own, format, a_depthFormat, writeMask, a_frontCCW, lines);
		};
		return spec;
	}

	DrawPipelines::Impl::PipelineSpec DrawPipelines::Impl::ForwardSpec(const RE::BSShader& a_source, const ForwardPipelineKey& a_key, const ForwardTargets& a_targets,
		bool a_frontCCW) const
	{
		const auto family = ForwardFamilyOf(a_key.flags);
		const bool familyKey = family != Api::DrawFamily::Count;
		const auto view = Extensions::ForwardKeyView(a_key.flags);
		const auto& viewKeys = Extensions::ViewEntryOf(view).keys;
		PipelineSpec spec;
		spec.line = { std::string(kForwardPipelineTag), ForwardManifestIdentity(a_key, a_targets, a_frontCCW) };
		spec.id = familyKey ? fmt::format("dclf.forward.{}", Extensions::DrawFamilyOf(family).program.keyName) :
		                      fmt::format("dclf.forward.{:08X}.{:08X}.{:X}.{:08X}.{:08X}", a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.flags, a_key.runtimeVertex,
								  a_key.runtimePixel);
		spec.what = fmt::format("{} runtime VS {:08X} PS {:08X}, colour {} colour 2 {} depth {}", DescribeKey(a_key), a_key.runtimeVertex, a_key.runtimePixel,
			static_cast<int>(a_targets.colour), static_cast<int>(a_targets.colour2), static_cast<int>(a_targets.depth));
		spec.shader = &a_source;
		const std::uint32_t pixelView = viewKeys.pixelDefine.empty() ? 0u : view.index + 1u;
		spec.programs = { familyKey ? ProgramId::DrawFamilyForward(family) :
									  ProgramId::Forward({ a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.runtimeVertex, a_key.runtimePixel, 0, pixelView }) };
		const auto cull = (a_key.flags & ForwardPipelineKey::kForwardTwoSided) ? rhi::CullMode::None : viewKeys.cullBackFaces ? rhi::CullMode::Back :
		                                                                                                                        rhi::CullMode::Front;
		spec.build = [device = device, zLayout = zLayout->GetHandle(), a_targets, cull, a_frontCCW, lines = (a_key.flags & ForwardPipelineKey::kForwardLines) != 0](
						 const ProgramList& a_programs) {
			const auto own = a_programs.front()->ForBuild();
			return BuildForward(device, zLayout, own, a_targets, cull, a_frontCCW, lines);
		};
		return spec;
	}

	DrawPipelines::Impl::Counters* DrawPipelines::Impl::KindCounters(const OwnKey& a_key)
	{
		switch (a_key.kind) {
		case OwnKey::Kind::Forward:
			return &lane.own.forwardCounters;
		case OwnKey::Kind::DrawFamily:
			return &lane.own.familyCounters[a_key.which];
		default:
			return nullptr;
		}
	}

	void DrawPipelines::Impl::TryRequest(const OwnKey& a_key)
	{
		auto& own = lane.own;
		if (!own.Wants(a_key))
			return;
		auto spec = [&]() -> std::optional<PipelineSpec> {
			const auto* input = lane.input.get();
			if (!input || !input->frontCCW)
				return std::nullopt;
			const bool mainTargets = input->targets.colorCount != 0 && input->targets.depth != DXGI_FORMAT_UNKNOWN;
			switch (a_key.kind) {
			case OwnKey::Kind::Forward:
				{
					const auto family = ForwardFamilyOf(a_key.forward.flags);
					const auto* source = family != Api::DrawFamily::Count ? lane.drawFamilySource[static_cast<std::size_t>(family)] : input->lighting;
					const auto view = Extensions::ForwardKeyView(a_key.forward.flags);
					if (!source || view == Api::kNoViewSet)
						return std::nullopt;
					const auto& targets = input->viewTargets[view.index];
					if (targets.colour == DXGI_FORMAT_UNKNOWN || targets.depth == DXGI_FORMAT_UNKNOWN)
						return std::nullopt;
					return ForwardSpec(*source, a_key.forward, targets, *input->frontCCW);
				}
			case OwnKey::Kind::DrawFamily:
				{
					const auto* source = lane.drawFamilySource[a_key.which];
					if (!source || !mainTargets || !input->states)
						return std::nullopt;
					return FamilySpec(*input, *source, static_cast<Api::DrawFamily>(a_key.which));
				}
			default:
				if (!input->utility || !mainTargets)
					return std::nullopt;
				return RefractionSpec(*input->utility, a_key, input->targets.depth, *input->frontCCW);
			}
		}();
		if (!spec) {
			own.blocked.push_back(a_key);
			return;
		}
		Request(own, a_key, std::move(*spec), completions->own);
	}

	void DrawPipelines::Impl::AdmitOwn()
	{
		AdmitFinished(lane.own, completions->own, [&](const OwnKey&, OwnEntry& a_entry, LivePipeline a_pipeline) {
			static_cast<LivePipeline&>(a_entry) = std::move(a_pipeline);
			++lane.versions.serial;
		});
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildRefraction(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, const ShaderProgram& a_program,
		DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW, bool a_lines)
	{
		CheckBindings(a_program[StageRole::Vertex].Reflection(), false);
		CheckBindings(a_program[StageRole::Pixel].Reflection(), true);
		auto built = std::make_shared<rhi::PipelinePtr>();
		PipelineDesc desc(a_layout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], a_depthFormat);
		desc.raster.rs.cull = rhi::CullMode::None;
		desc.raster.rs.frontCCW = a_frontCCW;
		desc.Lines(a_lines);
		desc.depth.ds.depthEnable = true;
		desc.depth.ds.depthWrite = false;
		desc.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
		desc.blend.bs.attachments[0].enable = false;
		desc.blend.bs.attachments[0].writeMask = static_cast<rhi::ColorWriteEnable>(a_writeMask & 0xF);
		desc.Colour(a_format);
		desc.Create(a_device, *built, "refraction");
		return built;
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildForward(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderProgram& a_program,
		ForwardTargets a_targets, rhi::CullMode a_cull, bool a_frontCCW, bool a_lines)
	{
		CheckPulledBindings(a_program[StageRole::Vertex].Reflection(), false);
		CheckPulledBindings(a_program[StageRole::Pixel].Reflection(), true, true);
		auto built = std::make_shared<rhi::PipelinePtr>();
		PipelineDesc desc(a_zLayout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], a_targets.depth);
		desc.raster.rs.cull = a_cull;
		desc.raster.rs.frontCCW = a_frontCCW;
		desc.Lines(a_lines);
		// The engine's depth mode 3, for the face's LOD.
		desc.depth.ds.depthEnable = true;
		desc.depth.ds.depthWrite = true;
		desc.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
		// The engine's write mask here is stale state, and the cube's alpha is not read.
		desc.Colour(a_targets.colour);
		if (a_targets.colour2 != DXGI_FORMAT_UNKNOWN)
			desc.Colour(a_targets.colour2);
		desc.Create(a_device, *built, desc.targets.rt.count > 1 ? "first-person forward" : "forward");
		return built;
	}

	rhi::PipelineHandle ForwardPipelineOf(const PipelineCatalog* a_catalog, const ForwardPipelineKey& a_key, const ForwardTargets& a_targets)
	{
		if (!a_catalog)
			return {};
		const auto view = Extensions::ForwardKeyView(a_key.flags);
		if (view == Api::kNoViewSet || !(a_catalog->viewTargets[view.index] == a_targets))
			return {};
		const auto* entry = a_catalog->FindForward(a_key);
		if (!entry || !entry->pipeline)
			return {};
		return (*static_cast<const rhi::PipelinePtr*>(entry->pipeline.get()))->GetHandle();
	}
}
