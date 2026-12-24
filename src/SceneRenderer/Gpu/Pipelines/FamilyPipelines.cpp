// Draw family pipelines, rebuilt with the main set, and the lane's admission of family, refraction and forward builds.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Views.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"

#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/Pipelines/SpirvReflection.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "ShaderCache.h"

#include <Tracy/Tracy.hpp>

#include <ORGModuleServices/PipelineRegistry.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <string_view>
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"

namespace SceneRenderer
{
	void DrawPipelines::RequestFamily(Api::DrawFamily a_family)
	{
		const auto f = static_cast<std::size_t>(a_family);
		if (impl->familyAsked[f].exchange(true, std::memory_order_acq_rel))
			return;
		impl->completions->familyRequest[f].store(true, std::memory_order_release);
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

	void DrawPipelines::Impl::TryRequestFamilies()
	{
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			TryRequestFamily(static_cast<Api::DrawFamily>(f));
	}

	void DrawPipelines::Impl::TakeFamilyRequests()
	{
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			if (completions->familyRequest[f].exchange(false, std::memory_order_acq_rel)) {
				lane.families[f].asked = true;
				precompile.familyStartupOnly[f] = false;
			}
	}

	void DrawPipelines::Impl::RetryFamilyPrograms(const ShaderPrograms::Finished& a_finished)
	{
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f) {
			if (a_finished.drawFamilyForward[f])
				lane.forward.RetryProgram(kDrawFamilyLaneSlots[f].forwardProgramId, [&](const auto& a_key) { TryRequestForward(a_key); });
			if (a_finished.drawFamily[f])
				TryRequestFamily(static_cast<Api::DrawFamily>(f));
		}
	}

	void DrawPipelines::Impl::TryRequestFamily(Api::DrawFamily a_family)
	{
		const auto f = static_cast<std::size_t>(a_family);
		auto& t = lane.families[f];
		if (!t.asked || t.requested || t.built || t.failed)
			return;
		const auto& family = Extensions::DrawFamilyOf(a_family);
		// Missing inputs arrive later, and DrainLane retries each pass.
		const auto* input = lane.input.get();
		auto* const source = lane.drawFamilySource[f];
		if (!input || !source || input->targets.colorCount == 0 || input->targets.depth == DXGI_FORMAT_UNKNOWN || !input->frontCCW || !input->states ||
			!zLayout || !FamilySignature(a_family))
			return;
		// Colour blends as the engine's write mode the program names. Another mode is asked of the render thread once. If inexpressible,
		// the family stays native.
		const auto& program = family.contribution.program;
		const std::uint32_t stateBits = std::uint32_t(program.writeMode) << kRasterWriteModeShift;
		const EngineState* state = nullptr;
		if (const auto liveState = input->states->find(stateBits); liveState != input->states->end()) {
			state = &liveState->second;
			precompile.familyRecordedBits[f] = ~0u;
		} else if (const auto recorded = precompile.recordedStates.find(stateBits); recorded != precompile.recordedStates.end()) {
			// The pipeline manifest's state, until the render thread reads the live one to check it against.
			state = &recorded->second;
			precompile.familyRecordedBits[f] = stateBits;
		}
		if (!state) {
			if (lane.statesAsked.insert(stateBits).second)
				completions->stateRequests.Push(stateBits);
			return;
		}
		if (!state->valid) {
			if (precompile.familyStartupOnly[f])
				return ForgetStartupFamily(f, fmt::format("write mode {}'s state cannot be read", program.writeMode));
			t.failed = true;
			t.counters.failed.fetch_add(1, std::memory_order_relaxed);
			lane.dirty = true;
			logger::warn("[DCLF] {}'s pipelines cannot be built: write mode {}'s state cannot be read; {}", family.label, program.writeMode, family.nativeNote);
			return;
		}
		ProgramFailure programFailed;
		const auto drawProgram = ShaderPrograms::Get().FindDrawFamily(a_family, *source, &programFailed);
		if (programFailed.failed) {
			if (precompile.familyStartupOnly[f])
				return ForgetStartupFamily(f, ProgramFailureReason(programFailed));
			RequireCompiled(programFailed);
			t.failed = t.programFailed = true;
			t.counters.failed.fetch_add(1, std::memory_order_relaxed);
			lane.dirty = true;
			return;
		}
		if (!drawProgram)
			return;
		const auto& inputTargets = input->targets;
		const auto blend = state->blend;
		auto manifestIdentity = DrawFamilyManifestIdentity(inputTargets, *input->frontCCW);
		auto manifestInputs = EngineStateWords(stateBits, *state);
		const std::string id = fmt::format("dclf.{}", family.keyName);
		const auto build = [device = device, zLayout = zLayout->GetHandle(), formats = inputTargets, blend, frontCCW = *input->frontCCW, colours = program.colours,
							   visibility = program.build == Api::DrawFamilyBuild::VisibilityThenResolve,
							   label = std::string_view(family.label)](const ShaderPrograms::DrawProgram& a_program) {
			return BuildDrawFamily(device, zLayout, &a_program, colours, visibility, formats, blend, frontCCW, label);
		};
		auto live = MakeLive(id, ShaderPrograms::SourcePathOf(*source), *drawProgram,
			[a_family, shader = source](ShaderPrograms::Rebuilt<ShaderPrograms::DrawProgram> a_done) {
				ShaderPrograms::Get().RebuildDrawFamily(a_family, *shader, std::move(a_done));
			},
			build);
		t.requested = true;
		// Built pipelines are listed in the pipeline manifest for the next startup, and failed ones are dropped from it.
		RequestBuild([build, drawProgram] { return build(*drawProgram); },
			[completions = completions, f, generation = lane.generation, live = std::move(live), manifestTag = DrawFamilyManifestTag(a_family),
				manifestIdentity = std::move(manifestIdentity), manifestInputs = std::move(manifestInputs)](Artifact a_artifact) {
				if (a_artifact)
					PipelineManifest::Get().Record(manifestTag, manifestIdentity, manifestInputs);
				else
					PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
				completions->family[f].Push({ generation, a_artifact, live });
				WakePipelineLane();
			});
		t.counters.requested.fetch_add(1, std::memory_order_relaxed);
		if (!precompile.families[f])
			logger::warn("[DCLF] on-demand pipeline build: {} (draw family), write mode {}", family.label, program.writeMode);
	}

	void DrawPipelines::Impl::AdmitFamiliesAndForward()
	{
		for (std::size_t d = 0; d < kDrawFamilyLanes; ++d) {
			auto& t = lane.families[d];
			const auto& family = Extensions::DrawFamilies()[d];
			completions->family[d].Drain([&](FamilyDone&& a_done) {
				if (a_done.generation != lane.generation)
					return;  // from an earlier generation
				lane.dirty = true;
				if (!a_done.artifact) {
					if (precompile.familyStartupOnly[d])
						return ForgetStartupFamily(d, a_done.artifact.error);
					t.failed = true;
					t.counters.failed.fetch_add(1, std::memory_order_relaxed);
					logger::warn("[DCLF] {}'s pipelines failed: {}; {}", family.label, a_done.artifact.error, family.nativeNote);
					return;
				}
				t.built = a_done.artifact.payload;
				t.slot = RegisterLive(a_done.live, t.built);
				t.counters.ready.fetch_add(1, std::memory_order_relaxed);
				logger::info("[DCLF] {} pipelines ready", family.label);
			});
		}
		auto& r = lane.refraction;
		completions->refraction.Drain([&](RefractionDone&& a_done) {
			if (a_done.generation != r.generation || !r.requested || r.built)
				return;  // built for earlier inputs
			lane.dirty = true;
			if (!a_done.artifact) {
				if (precompile.refractionStartupOnly)
					return ForgetStartupRefraction(a_done.artifact.error);
				r.failed = true;
				r.counters.failed.fetch_add(1, std::memory_order_relaxed);
				logger::warn("[DCLF] the refraction pipeline failed: {}; refraction draws nothing", a_done.artifact.error);
				return;
			}
			r.built = a_done.artifact.payload;
			r.slot = RegisterLive(a_done.live, r.built);
			r.counters.ready.fetch_add(1, std::memory_order_relaxed);
			logger::info("[DCLF] refraction pipeline ready (Utility {:08X}, refraction normals format {})", kRefractionTechnique, static_cast<int>(a_done.format));
		});
		auto& f = lane.forward;
		completions->forward.Drain([&](ForwardDone&& a_done) {
			if (a_done.generation != f.generation)
				return;  // from before a forward targets change
			const auto found = f.entries.find(a_done.key);
			if (found == f.entries.end())
				return;
			auto& entry = found->second;
			lane.dirty = true;
			if (!a_done.artifact) {
				if (StartupOnly(a_done.key))
					return ForgetStartupKey(a_done.key, a_done.artifact.error);
				entry.failed = true;
				f.counters.failed.fetch_add(1, std::memory_order_relaxed);
				if (f.loggedFailures++ < kMaxLoggedFailures)
					logger::warn("[DCLF] forward pipeline VS {:08X} PS {:08X} flags {:X} failed: {}", a_done.key.vertexDescriptor, a_done.key.pixelDescriptor, a_done.key.flags,
						a_done.artifact.error);
				return;
			}
			entry.built = a_done.artifact.payload;
			entry.slot = RegisterLive(a_done.live, entry.built);
			f.counters.ready.fetch_add(1, std::memory_order_relaxed);
		});
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildDrawFamily(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const ShaderPrograms::DrawProgram* a_program,
		std::uint8_t a_colours, bool a_visibility, TargetFormats a_targets, rhi::BlendState a_blend, bool a_frontCCW, std::string_view a_label)
	{
		const bool second = a_colours == 2;
		if (second != !a_program->vertex2.empty() || second != !a_program->pixel2.empty())
			throw std::runtime_error(fmt::format("its program's second colour stages do not match its {} colour programs", a_colours));
		auto stages = Parse<4>({ a_program->vertex, a_program->pixel, a_program->depthVertex, a_program->depthPixel });
		for (std::size_t i = 0; i < stages.size(); ++i)
			CheckPulledBindings(stages[i], i % 2 == 1);
		if (second) {
			const auto stages2 = Parse<2>({ a_program->vertex2, a_program->pixel2 });
			CheckPulledBindings(stages2[0], false);
			CheckPulledBindings(stages2[1], true);
		}
		struct Made
		{
			std::span<const std::byte> vertex;
			std::span<const std::byte> pixel;
			rhi::PipelinePtr& out;
			std::string_view name;
		};
		auto built = std::make_shared<FamilyBuilt>();
		const std::array<Made, 3> made{ { { a_program->depthVertex, a_program->depthPixel, built->depth, "depth" },
			{ a_program->vertex, a_program->pixel, built->colours[0], "colour" }, { a_program->vertex2, a_program->pixel2, built->colours[1], "colour 2" } } };
		for (std::size_t p = 0; p < (second ? 3u : 2u); ++p) {
			const bool colour = p > 0;
			// The resolve is a fullscreen draw without depth.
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
			const auto kind = Extensions::DrawFamilyOf(a_family).contribution.program.signature;
			const bool instanceWord = kind == Api::DrawFamilySignature::InstanceWordDrawInstanced || kind == Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced;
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
