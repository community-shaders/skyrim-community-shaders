// RenderGraphRuntime's shaders: the runtime DXC compiler, the pipeline registry, and shader hot reload (file changes and
// Shader Defines changes).
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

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
	// Never destroyed: a rebuild may complete while the process tears down (Shutdown releases what it holds of the device's).
	static auto* registry = [] {
		auto* made = new org::services::PipelineRegistry;
		// A reload's task only starts each rebuild in turn; their compiles go through the compiler's submitter.
		made->Configure([](org::services::ServiceTask a_task) {
			return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Preparation, "ORG pipeline reload", std::move(a_task));
		});
		return made;
	}();
	return registry;
}

void RenderGraphRuntime::RequestShaderReload(std::string_view a_changedFile, bool a_force)
{
	logger::info("[ORG] shader reload asked: {}{}", a_changedFile.empty() ? std::string("every live pipeline") : fmt::format("the live pipelines built from {}", a_changedFile),
		a_force ? ", each swapped even if unchanged" : "");
	PipelineRegistry()->RequestReload(a_changedFile, a_force);
}

namespace
{
	/** @brief RequestDefinesReload's file scans still running. */
	std::atomic<int> definesScans{ 0 };

	/** @brief Whether a_text names a_name as a whole identifier. */
	bool NamesIdentifier(std::string_view a_text, std::string_view a_name)
	{
		const auto identifier = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
		for (auto at = a_text.find(a_name); at != std::string_view::npos; at = a_text.find(a_name, at + 1)) {
			const bool before = at > 0 && identifier(a_text[at - 1]);
			const bool after = at + a_name.size() < a_text.size() && identifier(a_text[at + a_name.size()]);
			if (!before && !after)
				return true;
		}
		return false;
	}
}

void RenderGraphRuntime::RequestDefinesReload(std::uint64_t a_from, std::uint64_t a_to)
{
	const auto before = globals::state->GetDefinesAt(a_from);
	const auto after = globals::state->GetDefinesAt(a_to);
	if (!before || !after)
		return;
	// The names added, removed or given another value.
	std::vector<std::string> changed;
	for (const auto* list : { before.get(), after.get() }) {
		const auto* other = list == before.get() ? after.get() : before.get();
		for (const auto& define : *list)
			if (std::ranges::find(*other, define) == other->end() && std::ranges::find(changed, define.first) == changed.end())
				changed.push_back(define.first);
	}
	if (changed.empty())
		return;
	// The shader files are read off the render thread. Only the files that name a changed define, and the files that include
	// those, are reloaded: a define no shader reads changes no binary. The registry rebuilds every entry for a file no entry is
	// built from (an include).
	definesScans.fetch_add(1, std::memory_order_acq_rel);
	const bool posted = RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "ORG defines reload", [changed, a_from, a_to] {
		struct ScanDone
		{
			~ScanDone() { definesScans.fetch_sub(1, std::memory_order_acq_rel); }
		} scanDone;
		const auto& files = ShaderSourceFiles();
		std::vector<std::string> texts(files.size());
		std::vector<std::size_t> reload;
		for (std::size_t i = 0; i < files.size(); ++i) {
			std::ifstream in(files[i], std::ios::binary);
			texts[i].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			if (std::ranges::any_of(changed, [&](const std::string& a_name) { return NamesIdentifier(texts[i], a_name); }))
				reload.push_back(i);
		}
		// Add each includer of a file in the set, by its file name in an #include, until no file is added.
		for (std::size_t next = 0; next < reload.size(); ++next) {
			const auto name = files[reload[next]].filename().string();
			for (std::size_t i = 0; i < files.size(); ++i) {
				if (std::ranges::find(reload, i) != reload.end())
					continue;
				for (auto at = texts[i].find(name); at != std::string::npos; at = texts[i].find(name, at + 1)) {
					const char end = at + name.size() < texts[i].size() ? texts[i][at + name.size()] : ' ';
					const char start = at > 0 ? texts[i][at - 1] : ' ';
					if ((end == '"' || end == '>') && (start == '"' || start == '/' || start == '\\' || start == '<')) {
						reload.push_back(i);
						break;
					}
				}
			}
		}
		std::string names;
		for (const auto& name : changed)
			names += (names.empty() ? "" : ", ") + name;
		if (reload.empty()) {
			logger::info("[ORG] Shader Defines changed (revision {} to {}: {}): no shader reads them, so no pipeline is rebuilt", a_from, a_to, names);
			return;
		}
		std::string list;
		for (const auto i : reload) {
			const auto file = files[i].generic_string();
			list += (list.empty() ? "" : ", ") + files[i].filename().string();
			PipelineRegistry()->RequestReload(file);
		}
		logger::info("[ORG] Shader Defines changed (revision {} to {}: {}): the live pipelines built from {} files are built again: {}", a_from, a_to, names,
			reload.size(), list.substr(0, 1500));
	});
	if (!posted) {
		logger::warn("[ORG] Shader Defines changed (revision {} to {}): the file scan could not be posted; every live pipeline is built again", a_from, a_to);
		PipelineRegistry()->RequestReload();
		definesScans.fetch_sub(1, std::memory_order_acq_rel);
	}
}

bool RenderGraphRuntime::DefinesReloadSettled()
{
	const auto& registry = *PipelineRegistry();
	return definesScans.load(std::memory_order_acquire) == 0 && registry.Idle() && RenderGraph::PipelineVersions::Adopted() >= registry.Generation();
}

void RenderGraphRuntime::ServicePipelineReload()
{
	auto& registry = *PipelineRegistry();
	// A Shader Defines change (the user's field, or a feature define such as LLF's visualisation) rebuilds the live pipelines
	// whose shaders read a changed define, as a shader file reload does (RequestDefinesReload). Frames keep the old pipelines
	// until the graphs adopt the new versions. A program built later reads the new defines itself (ProgramBuild::RefreshDefines).
	if (const auto definesRevision = globals::state->GetDefinesRevision(); definesRevision != definesRevisionSeen) {
		if (definesRevisionSeen && impl)
			RequestDefinesReload(definesRevisionSeen, definesRevision);
		definesRevisionSeen = definesRevision;
	}
	const auto result = registry.Service();
	// A reload still running logs its progress every 10 s, naming rebuilds that are not in yet.
	if (const auto running = registry.Running(); running && running->seconds >= reloadProgressLoggedAt + 10.0) {
		reloadProgressLoggedAt = running->seconds;
		std::string waiting;
		for (const auto& id : running->waiting)
			waiting += (waiting.empty() ? "" : "; ") + id;
		logger::info("[ORG] shader reload running {:.0f} s: {} of {} rebuilds in; waiting on {}", running->seconds, running->entries - running->remaining, running->entries,
			waiting.substr(0, 1500));
	} else if (!running) {
		reloadProgressLoggedAt = 0.0;
	}
	if (result.finished) {
		const auto outcome = registry.LastReload();
		logger::info("[ORG] shader reload: {} of {} pipelines rebuilt ({} failed, {} unchanged) in {:.2f} s off the render thread; {} new versions at pipeline "
					 "generation {}",
			outcome.rebuilt, outcome.entries, outcome.failed, outcome.unchanged, outcome.seconds, result.published, outcome.generation);
		for (const auto& error : outcome.errors)
			logger::error("[ORG] shader reload: {} (it keeps its pipeline)", error.substr(0, 2000));
	}
	if (result.published)
		pipelineGenerationPublished = (std::max)(pipelineGenerationPublished, registry.Generation());
	// The new versions are an event: every graph is built again off the render thread, and the revision that carries the new
	// ShaderGeneration adopts them once every graph is at it (RenderGraph/PipelineVersions.h). Frames keep the old versions meanwhile.
	// Render owner only: a loading screen's thread presents too, and the adopted values are the render thread's.
	if (pipelineGenerationPublished > pipelineGenerationRaised && impl && impl->builds && FrameAnchors::IsRenderOwner()) {
		pipelineGenerationRaised = pipelineGenerationPublished;
		const auto why = fmt::format("shader reload {}: pipeline generation {}", registry.LastReload().serial, pipelineGenerationRaised);
		RenderGraph::Builds::Wanted wanted;
		wanted.all = true;
		RenderGraph::Builds::Ask(std::move(wanted), why);
		(void)RenderGraph::Frame::Vars::Set(RenderGraph::Frame::Vars::ShaderGeneration(), pipelineGenerationRaised, why);
		logger::info("[ORG] {}: every graph is built again off the render thread; the revision that carries it adopts them", why);
	}
	// The versions no graph or kept recording pins any more go once the retirement clock passes everything submitted so far.
	if (impl && impl->host) {
		registry.Release(RenderGraph::Frame::Retirement::SubmittedPoint());
		registry.Retire(RenderGraph::Frame::Retirement::Clock()->Completed());
	} else {
		registry.Release(0);
		registry.Retire(~0ull);
	}
}

const std::vector<std::filesystem::path>& RenderGraphRuntime::ShaderSourceFiles()
{
	// Scanned once, and again after each shader reload that added or removed files. The reference stays valid until this thread's next call.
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
