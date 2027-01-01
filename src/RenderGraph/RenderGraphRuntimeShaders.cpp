// RenderGraphRuntime's shaders: the DXC compiler, the pipeline registry and hot reload.

#include "RenderGraphRuntimeInternal.h"

org::services::ShaderCompiler* RenderGraphRuntime::ShaderCompiler()
{
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	return impl ? impl->shaderCompiler.get() : nullptr;
#else
	return nullptr;
#endif
}

org::services::PipelineRegistry* RenderGraphRuntime::PipelineRegistry()
{
	// Never destroyed: a rebuild may complete while the process tears down.
	static auto* registry = [] {
		auto* made = new org::services::PipelineRegistry;
		// The task only starts the rebuilds. The compiler's submitter runs the compiles.
		made->Configure([](org::services::ServiceTask a_task) {
			return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Preparation, "ORG pipeline reload", std::move(a_task));
		});
		made->SetInputs([] { return globals::state->GetCommonDefinesRevision(); });
		return made;
	}();
	return registry;
}

void RenderGraphRuntime::RequestShaderReload(std::string_view a_changedFile, bool a_force)
{
	logger::info("[ORG] shader reload asked: {}{}", a_changedFile.empty() ? std::string("every live pipeline") : fmt::format("the live pipelines built from {}", a_changedFile),
		a_force ? ", each swapped even if unchanged" : "");
	// Programs asked for before the registry serves the request read the files as they are now too.
	Util::BeginShaderStoreGeneration();
	PipelineRegistry()->RequestReload(a_changedFile, a_force);
}

bool RenderGraphRuntime::DefinesReloadSettled()
{
	const auto& registry = *PipelineRegistry();
	return registry.Idle() && RenderGraph::PipelineVersions::Adopted() >= registry.Generation();
}

void RenderGraphRuntime::ServicePipelineReload()
{
	auto& registry = *PipelineRegistry();
	// Frames keep the old pipelines until the graphs adopt the new versions.
	if (const auto definesRevision = globals::state->GetDefinesRevision(); definesRevision != definesRevisionSeen) {
		if (definesRevisionSeen && impl)
			RequestShaderReload();
		definesRevisionSeen = definesRevision;
	}
	const auto result = registry.Service();
	if (result.superseded) {
		reloadProgressLoggedAt = 0.0;
		const auto running = registry.Running(0);
		logger::info("[ORG] shader reload: a newer one took the running one's place, whose pipelines are dropped; {} to rebuild", running ? running->entries : 0u);
	}
	if (const auto running = registry.Running(); running && running->seconds >= reloadProgressLoggedAt + 10.0) {
		reloadProgressLoggedAt = running->seconds;
		const auto waiting = fmt::format("{}", fmt::join(running->waiting, "; "));
		logger::info("[ORG] shader reload running {:.0f} s: {} of {} rebuilds in; waiting on {}", running->seconds, running->entries - running->remaining, running->entries,
			waiting.substr(0, 1500));
	} else if (!running) {
		reloadProgressLoggedAt = 0.0;
	}
	if (result.finished) {
		const auto outcome = registry.LastReload();
		logger::info(
			"[ORG] shader reload: {} of {} pipelines rebuilt ({} failed, {} unchanged) in {:.2f} s off the render thread; {} new versions at pipeline "
			"generation {}",
			outcome.rebuilt, outcome.entries, outcome.failed, outcome.unchanged, outcome.seconds, result.published, outcome.generation);
		for (const auto& error : outcome.errors)
			logger::error("[ORG] shader reload: {} (it keeps its pipeline)", error.substr(0, 2000));
	}
	if (result.published)
		pipelineGenerationPublished = (std::max)(pipelineGenerationPublished, registry.Generation());
	// Every graph is built again off the render thread, and the revision with the new ShaderGeneration adopts the versions once all are at it.
	// Render owner only: a loading screen's thread presents too.
	if (pipelineGenerationPublished > pipelineGenerationRaised && impl && FrameAnchors::IsRenderOwner()) {
		pipelineGenerationRaised = pipelineGenerationPublished;
		const auto why = fmt::format("shader reload {}: pipeline generation {}", registry.LastReload().serial, pipelineGenerationRaised);
		RenderGraph::Builds::Wanted wanted;
		wanted.all = true;
		RenderGraph::Builds::Ask(std::move(wanted), why);
		(void)RenderGraph::Frame::Vars::Set(RenderGraph::Frame::Vars::ShaderGeneration(), pipelineGenerationRaised, why);
		logger::info("[ORG] {}: every graph is built again off the render thread; the revision that carries it adopts them", why);
	}
	// Versions nothing pins go once the GPU is past what was submitted so far.
	if (impl) {
		registry.Release(RenderGraph::Frame::Retirement::SubmittedPoint());
		registry.Retire(RenderGraph::Frame::Retirement::Clock()->Completed());
	} else {
		registry.Release(0);
		registry.Retire(~0ull);
	}
}

const std::vector<std::filesystem::path>& RenderGraphRuntime::ShaderSourceFiles()
{
	// Scanned again after a reload that added or removed files. The reference stays valid until this thread's next call.
	static std::mutex mutex;
	static std::shared_ptr<const std::vector<std::filesystem::path>> current;
	static std::uint64_t scannedFor = ~0ull;
	thread_local std::shared_ptr<const std::vector<std::filesystem::path>> held;
	const std::uint64_t generation = PipelineRegistry()->SourcesGeneration();
	std::scoped_lock lock(mutex);
	if (!current || scannedFor != generation) {
		auto found = std::make_shared<std::vector<std::filesystem::path>>();
		std::error_code ec;
		for (auto it = std::filesystem::recursive_directory_iterator(kShaderDirectory, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			const auto extension = it->path().extension();
			if (it->is_regular_file() && (extension == ".hlsl" || extension == ".hlsli"))
				found->push_back(it->path());
		}
		current = std::move(found);
		scannedFor = generation;
	}
	held = current;
	return *held;
}
