#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"

namespace SceneRenderer
{
	void DrawPipelines::UseFamily(Api::DrawFamily a_family, bool a_used)
	{
		if (impl->familyUsed[static_cast<std::size_t>(a_family)].exchange(a_used, std::memory_order_acq_rel) != a_used)
			WakePipelineLane();
	}

	void DrawPipelines::SetFamilyInputs(Api::DrawFamily a_family, RE::BSShader& a_shader)
	{
		auto& source = impl->drawFamilySource[static_cast<std::size_t>(a_family)];
		if (source.load(std::memory_order_relaxed) == &a_shader || !Enabled())
			return;
		source.store(&a_shader, std::memory_order_release);
		WakePipelineLane();
	}

	bool DrawPipelines::Impl::TakeDrawFamilySources()
	{
		bool changed = false;
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			if (auto* source = drawFamilySource[f].load(std::memory_order_acquire); source != lane.drawFamilySource[f]) {
				lane.drawFamilySource[f] = source;
				changed = true;
			}
		return changed;
	}

	DrawPipelines::Impl::PipelineSpec DrawPipelines::Impl::FamilySpec(const FrameInput& a_input, const RE::BSShader& a_source, Api::DrawFamily a_family) const
	{
		const auto& program = Extensions::DrawFamilyOf(a_family).program;
		PipelineSpec spec;
		spec.line = { DrawFamilyManifestTag(a_family), DrawFamilyManifestIdentity(a_input.targets, *a_input.frontCCW) };
		spec.id = fmt::format("dclf.{}", program.keyName);
		spec.what = fmt::format("{} (draw family), write mode {}", program.label, program.writeMode);
		spec.shader = &a_source;
		spec.programs = { ProgramId::DrawFamily(a_family) };
		if (!FamilySignature(a_family)) {
			spec.error = "its draw signature was not made";
			return spec;
		}
		std::string stateError;
		const auto state = EngineStateOf(*a_input.states, std::uint32_t(program.writeMode) << kRasterWriteModeShift, stateError);
		if (!stateError.empty()) {
			spec.error = fmt::format("write mode {}'s state cannot be built: {}", program.writeMode, stateError);
			return spec;
		}
		spec.build = [device = device, zLayout = zLayout->GetHandle(), formats = a_input.targets, blend = state.blend, frontCCW = *a_input.frontCCW, colours = program.colours,
						 visibility = program.build == Api::DrawFamilyBuild::VisibilityThenResolve, label = program.label](const ProgramList& a_programs) {
			const auto own = a_programs.front()->ForBuild();
			return BuildDrawFamily(device, zLayout, own, colours, visibility, formats, blend, frontCCW, label);
		};
		return spec;
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildDrawFamily(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderProgram& a_program,
		std::uint8_t a_colours, bool a_visibility, TargetFormats a_targets, rhi::BlendState a_blend, bool a_frontCCW, std::string_view a_label)
	{
		const bool second = a_colours == 2;
		if (second != !a_program[StageRole::Vertex2].empty() || second != !a_program[StageRole::Pixel2].empty())
			throw std::runtime_error(fmt::format("its program's second colour stages do not match its {} colour programs", a_colours));
		for (const auto* stage : { &a_program[StageRole::Vertex], &a_program[StageRole::DepthVertex], &a_program[StageRole::Vertex2] })
			if (!stage->empty())
				CheckPulledBindings(stage->Reflection(), false);
		for (const auto* stage : { &a_program[StageRole::Pixel], &a_program[StageRole::DepthPixel], &a_program[StageRole::Pixel2] })
			if (!stage->empty())
				CheckPulledBindings(stage->Reflection(), true);
		struct Made
		{
			std::span<const std::byte> vertex;
			std::span<const std::byte> pixel;
			rhi::PipelinePtr& out;
			std::string_view name;
		};
		auto built = std::make_shared<FamilyBuilt>();
		const std::array<Made, 3> made{ { { a_program[StageRole::DepthVertex], a_program[StageRole::DepthPixel], built->depth, "depth" },
			{ a_program[StageRole::Vertex], a_program[StageRole::Pixel], built->colours[0], "colour" }, { a_program[StageRole::Vertex2], a_program[StageRole::Pixel2], built->colours[1], "colour 2" } } };
		for (std::size_t p = 0; p < (second ? 3u : 2u); ++p) {
			const bool colour = p > 0;
			const bool resolve = colour && a_visibility;
			PipelineDesc desc(a_zLayout, made[p].vertex, made[p].pixel, resolve ? DXGI_FORMAT_UNKNOWN : a_targets.depth);
			desc.raster.rs.cull = rhi::CullMode::None;  // the engine draws tree LOD with culling off in both passes
			desc.raster.rs.frontCCW = a_frontCCW;
			desc.depth.ds.depthEnable = !resolve;
			desc.depth.ds.depthWrite = !colour;
			desc.depth.ds.depthFunc = colour ? rhi::CompareOp::Equal : rhi::CompareOp::Less;
			if (colour) {
				desc.blend.bs = a_blend;
				desc.Colours(a_targets);
			} else if (a_visibility) {
				desc.Colour(kFamilyIdFormat);
			}
			desc.Create(a_device, made[p].out, fmt::format("{} {}", a_label, made[p].name));
		}
		built->frontCCW = a_frontCCW;
		return built;
	}

	struct ForwardPipelineAccess
	{
		static bool Family(const PipelineCatalog* a_catalog, Api::DrawFamily a_family, FamilyPipelines& a_out)
		{
			auto& drawPipelines = DrawPipelines::Get();
			const auto& impl = *drawPipelines.impl;
			const auto f = static_cast<std::size_t>(a_family);
			const auto& signature = impl.FamilySignature(a_family);
			if (!a_catalog || !a_catalog->families[f].pipelines || !signature)
				return false;
			const auto* built = static_cast<const DrawPipelines::Impl::FamilyBuilt*>(a_catalog->families[f].pipelines.get());
			const auto kind = Extensions::DrawFamilyOf(a_family).program.signature;
			const bool instanceWord = kind == Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced;
			a_out = FamilyPipelines{ built->depth->GetHandle(), built->colours[0]->GetHandle(), built->colours[1] ? built->colours[1]->GetHandle() : rhi::PipelineHandle{},
				signature->GetHandle(), instanceWord && !impl.instanceWord ? 4u : 0u, built->frontCCW ? 1u : 0u };
			return true;
		}
	};

	bool CatalogFamilyPipelines(const PipelineCatalog* a_catalog, Api::DrawFamily a_family, FamilyPipelines& a_out)
	{
		return ForwardPipelineAccess::Family(a_catalog, a_family, a_out);
	}
}
