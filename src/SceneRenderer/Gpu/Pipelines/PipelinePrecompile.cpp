// The startup pipeline step: builds every pipeline the manifests list before the main menu, only to fill the driver's caches.

#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/PipelineCache.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/Pipelines/DrawFamilyLaneSlots.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Hash.h"
#include "Utils/SharedShaderStore.h"
#include "Utils/Switches.h"

#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"

namespace SceneRenderer
{
	namespace PipelinePrecompileDetail
	{
		// The main targets (count, 8 formats, depth) and the winding.
		constexpr std::size_t kDrawFamilyIdentityWords = 10 + 1;
		// The normals format, the depth format, the write mask and the winding.
		constexpr std::size_t kRefractionIdentityWords = 4;
		constexpr std::uint32_t kLastCullMode = static_cast<std::uint32_t>(rhi::CullMode::Back);

		std::uint32_t FloatWord(float a_value) { return std::bit_cast<std::uint32_t>(a_value); }
		float WordFloat(std::uint32_t a_word) { return std::bit_cast<float>(a_word); }

		/** @brief The count, 8 formats and the depth format. */
		void AppendTargetWords(PipelineWords& a_words, const TargetFormats& a_targets)
		{
			a_words.push_back(a_targets.colorCount);
			for (const auto format : a_targets.colors)
				a_words.push_back(static_cast<std::uint32_t>(format));
			a_words.push_back(static_cast<std::uint32_t>(a_targets.depth));
		}

		/** @brief False when malformed. */
		bool ReadTargetWords(const std::uint32_t* a_words, TargetFormats& a_targets)
		{
			a_targets.colorCount = a_words[0];
			if (a_targets.colorCount > a_targets.colors.size())
				return false;
			for (std::size_t i = 0; i < a_targets.colors.size(); ++i)
				a_targets.colors[i] = static_cast<DXGI_FORMAT>(a_words[1 + i]);
			a_targets.depth = static_cast<DXGI_FORMAT>(a_words[1 + a_targets.colors.size()]);
			return true;
		}

		using Clock = std::chrono::steady_clock;
	}

	namespace
	{
		/** @brief The first kMainManifestKeyWords of a main or deferred range line's identity. */
		PipelineWords KeyWords(const PipelineKey& a_key)
		{
			return { a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.rasterFlags, a_key.passDescriptor, static_cast<std::uint32_t>(a_key.vertexLayout),
				static_cast<std::uint32_t>(a_key.vertexLayout >> 32), a_key.runtimeVertex, a_key.runtimePixel };
		}
		void ReadKeyWords(const PipelineWords& a_words, PipelineKey& a_key)
		{
			a_key.vertexDescriptor = a_words[0];
			a_key.pixelDescriptor = a_words[1];
			a_key.rasterFlags = a_words[2];
			a_key.passDescriptor = a_words[3];
			a_key.vertexLayout = std::uint64_t{ a_words[4] } | (std::uint64_t{ a_words[5] } << 32);
			a_key.runtimeVertex = a_words[6];
			a_key.runtimePixel = a_words[7];
		}
	}

	std::string DrawPipelines::Impl::MainManifestTag(const PipelineKey& a_key)
	{
		const auto family = KeyFamily(a_key.rasterFlags);
		if (family == Api::ProgramFamily::Count)
			return "lighting";
		std::string tag(Extensions::FamilyRules(a_key.rasterFlags).deferredRanges ? kDeferredPipelineTagPrefix : std::string_view());
		return tag += Extensions::ProgramFamilyOf(family).keyName;
	}

	DrawPipelines::Impl::PipelineLine DrawPipelines::Impl::MainManifestLine(const PipelineKey& a_key, const TargetFormats& a_targets, bool a_frontCCW)
	{
		PipelineLine line{ MainManifestTag(a_key), KeyWords(a_key) };
		if (!line.tag.starts_with(kDeferredPipelineTagPrefix))
			PipelinePrecompileDetail::AppendTargetWords(line.words, a_targets);
		line.words.push_back(a_frontCCW ? 1u : 0u);
		return line;
	}

	bool DrawPipelines::Impl::MainFromManifest(std::string_view a_tag, const PipelineWords& a_identity, PipelineKey& a_key, TargetFormats& a_targets, bool& a_frontCCW)
	{
		const bool deferred = a_tag.starts_with(kDeferredPipelineTagPrefix);
		if (a_identity.size() != (deferred ? kMainManifestKeyWords + 1 : kMainManifestIdentityWords) || a_identity.back() > 1)
			return false;
		if (!deferred && !PipelinePrecompileDetail::ReadTargetWords(a_identity.data() + kMainManifestKeyWords, a_targets))
			return false;
		ReadKeyWords(a_identity, a_key);
		a_frontCCW = a_identity.back() != 0;
		return MainManifestTag(a_key) == a_tag;
	}

	PipelineWords DrawPipelines::Impl::ShadowManifestIdentity(const ShadowPipelineKey& a_key, const ShadowRasterState& a_state)
	{
		using namespace PipelinePrecompileDetail;
		return { a_key.technique, a_key.rasterFlags, static_cast<std::uint32_t>(a_key.vertexLayout), static_cast<std::uint32_t>(a_key.vertexLayout >> 32),
			static_cast<std::uint32_t>(a_state.depthFormat), FloatWord(a_state.depthBias), FloatWord(a_state.depthBiasClamp), FloatWord(a_state.slopeScaledDepthBias),
			static_cast<std::uint32_t>(a_state.cull), a_state.frontCCW ? 1u : 0u, (a_state.depthClip ? 1u : 0u) | (a_state.windowClip ? 2u : 0u) };
	}

	bool DrawPipelines::Impl::ShadowFromManifest(const PipelineWords& a_identity, ShadowPipelineKey& a_key, ShadowRasterState& a_state)
	{
		using namespace PipelinePrecompileDetail;
		if (a_identity.size() != kShadowManifestIdentityWords)
			return false;
		const auto* w = a_identity.data();
		if (w[8] > kLastCullMode || w[9] > 1 || w[10] > 3)
			return false;
		a_key = ShadowPipelineKey{};
		a_key.technique = w[0];
		a_key.rasterFlags = w[1];
		a_key.vertexLayout = std::uint64_t{ w[2] } | (std::uint64_t{ w[3] } << 32);
		a_state.depthFormat = static_cast<DXGI_FORMAT>(w[4]);
		a_state.depthBias = WordFloat(w[5]);
		a_state.depthBiasClamp = WordFloat(w[6]);
		a_state.slopeScaledDepthBias = WordFloat(w[7]);
		a_state.cull = static_cast<rhi::CullMode>(w[8]);
		a_state.frontCCW = w[9] != 0;
		a_state.depthClip = (w[10] & 1u) != 0;
		a_state.windowClip = (w[10] & 2u) != 0;
		return true;
	}

	PipelineWords DrawPipelines::Impl::ForwardManifestIdentity(const ForwardPipelineKey& a_key, const ForwardTargets& a_targets, bool a_frontCCW)
	{
		return { a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.flags, a_key.runtimeVertex, a_key.runtimePixel, static_cast<std::uint32_t>(a_targets.colour),
			static_cast<std::uint32_t>(a_targets.depth), static_cast<std::uint32_t>(a_targets.colour2), a_frontCCW ? 1u : 0u };
	}

	bool DrawPipelines::Impl::ForwardFromManifest(const PipelineWords& a_identity, ForwardPipelineKey& a_key, ForwardTargets& a_targets, bool& a_frontCCW)
	{
		using namespace PipelinePrecompileDetail;
		if (a_identity.size() != kForwardManifestIdentityWords || a_identity[8] > 1)
			return false;
		a_key = ForwardPipelineKey{ a_identity[0], a_identity[1], a_identity[2], a_identity[3], a_identity[4] };
		a_targets.colour = static_cast<DXGI_FORMAT>(a_identity[5]);
		a_targets.depth = static_cast<DXGI_FORMAT>(a_identity[6]);
		a_targets.colour2 = static_cast<DXGI_FORMAT>(a_identity[7]);
		a_frontCCW = a_identity[8] != 0;
		return a_targets.colour != DXGI_FORMAT_UNKNOWN && a_targets.depth != DXGI_FORMAT_UNKNOWN;
	}

	std::string DrawPipelines::Impl::DrawFamilyManifestTag(Api::DrawFamily a_family)
	{
		return std::string(kDrawFamilyPipelineTagPrefix) += Extensions::DrawFamilyOf(a_family).program.keyName;
	}

	PipelineWords DrawPipelines::Impl::DrawFamilyManifestIdentity(const TargetFormats& a_targets, bool a_frontCCW)
	{
		PipelineWords words;
		PipelinePrecompileDetail::AppendTargetWords(words, a_targets);
		words.push_back(a_frontCCW ? 1u : 0u);
		return words;
	}

	PipelineWords DrawPipelines::Impl::RefractionManifestIdentity(DXGI_FORMAT a_format, DXGI_FORMAT a_depthFormat, std::uint8_t a_writeMask, bool a_frontCCW)
	{
		return { static_cast<std::uint32_t>(a_format), static_cast<std::uint32_t>(a_depthFormat), a_writeMask, a_frontCCW ? 1u : 0u };
	}

	void DrawPipelines::PrepareStages()
	{
		auto& p = impl->warmUp;
		const auto* lighting = ShaderPrograms::LoadedLightingShader();
		if (!lighting || !Enabled() || !impl->targetsKnown.load(std::memory_order_acquire) || ::Switches::Value("CS_DCLF_PIPELINE_PRECOMPILE") == "0" ||
			!ShaderPrograms::Get().CanPrepareStages())
			return;
		for (std::size_t f = 0; f < Extensions::kProgramFamilies; ++f)
			if (!ShaderPrograms::FamilyShader(static_cast<Api::ProgramFamily>(f)))
				return;
		if (std::uint32_t none = Impl::WarmUp::kNoStageBase; !p.stageBase.compare_exchange_strong(none, ShaderPrograms::CountStages().finished, std::memory_order_acq_rel))
			return;
		(void)::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(), ::RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu,
			"DCLF startup stages", [this, lighting](const org::async::TaskContext&) {
				std::string sources;
				const auto lines = StartupPipelineLines(sources);
				auto& programs = ShaderPrograms::Get();
				std::uint32_t asked = 0;
				for (const auto& [tag, tagLines] : lines) {
					if (!IsMainPipelineTag(tag))
						continue;
					for (const auto& identity : tagLines) {
						PipelineKey key{};
						TargetFormats lineTargets = Targets();
						bool frontCCW = false;
						// The lines the step skips are skipped here too. The step reports the malformed ones.
						if (!Impl::MainFromManifest(tag, identity, key, lineTargets, frontCCW) || !(lineTargets == Targets()))
							continue;
						const auto family = KeyFamily(key.rasterFlags);
						const auto* shader = family == Api::ProgramFamily::Count ? lighting : ShaderPrograms::FamilyShader(family);
						if (!shader)
							continue;
						programs.PrepareStages(ProgramId::Of(key), *shader);
						++asked;
					}
				}
				const auto counts = ShaderPrograms::CountStages();
				logger::info("[DCLF] pipeline precompile: the stages of {} listed pipelines asked for ahead, {} to read or compile", asked, counts.requested - counts.finished);
			});
	}

	void DrawPipelines::StartPrecompile()
	{
		using namespace PipelinePrecompileDetail;
		using Spec = Impl::PipelineSpec;
		auto& p = impl->warmUp;
		if (p.started || !Enabled() || !HasTargetFormats())
			return;
		p.started = true;
		if (::Switches::Value("CS_DCLF_PIPELINE_PRECOMPILE") == "0") {
			logger::info("[DCLF] pipeline precompile: off (CS_DCLF_PIPELINE_PRECOMPILE=0); each pipeline builds when first drawn");
			return;
		}
		const auto startedAt = Clock::now();
		// What a world frame's capture posts, and none has run yet.
		if (impl->ReadInputs())
			impl->PostInput();
		const Impl::FrameInput& input = impl->renderInput;
		const auto* utility = CS_ENGINE_READ(Shaders, globals::game::utilityShader);
		std::array<const RE::BSShader*, kDrawFamilyLanes> familySource{};
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			familySource[f] = static_cast<const RE::BSShader*>(Extensions::DrawFamilies()[f].frame.programSource());

		auto job = std::make_unique<Impl::WarmUpJob>();
		std::uint32_t malformed = 0;
		const auto skip = [&](std::uint32_t& a_count) {
			++a_count;
			return std::nullopt;
		};
		// Nothing for a malformed line, and for one of other targets, another winding or a feature not drawn this session. The list keeps it.
		const auto specOf = [&](const std::string& a_tag, const PipelineWords& a_words) -> std::optional<Spec> {
			auto& other = job->otherTargets;
			bool frontCCW = false;
			if (a_tag == kShadowPipelineTag) {
				ShadowPipelineKey key{};
				Impl::ShadowRasterState raster{};
				if (!Impl::ShadowFromManifest(a_words, key, raster))
					return skip(malformed);
				if (!input.utility || (raster.depthFormat != input.shadowFormat && raster.depthFormat != input.occlusionFormat) ||
					(raster.windowClip && Extensions::SunCasters().clipIds.empty()))
					return skip(other);
				return impl->ShadowSpec(*input.utility, key, raster);
			}
			if (a_tag == kForwardPipelineTag) {
				ForwardPipelineKey key{};
				ForwardTargets targets{};
				if (!Impl::ForwardFromManifest(a_words, key, targets, frontCCW))
					return skip(malformed);
				const auto family = ForwardFamilyOf(key.flags);
				const auto* source = family == Api::DrawFamily::Count ? input.lighting : familySource[static_cast<std::size_t>(family)];
				// A view with a second colour target draws into the main pass's first two (the first person), which HDR changes.
				const bool mainColours = targets.colour2 == DXGI_FORMAT_UNKNOWN || (targets.colour == Targets().colors[0] && targets.colour2 == Targets().colors[1]);
				if (!source || !mainColours || Extensions::ForwardKeyView(key.flags) == Api::kNoViewSet || frontCCW != input.frontCCW)
					return skip(other);
				return impl->ForwardSpec(*source, key, targets, frontCCW);
			}
			if (a_tag == kRefractionPipelineTag) {
				if (a_words.size() != kRefractionIdentityWords || a_words[2] > 0xF || a_words[3] > 1)
					return skip(malformed);
				const Impl::OwnKey key{ .kind = Impl::OwnKey::Kind::Refraction, .format = static_cast<DXGI_FORMAT>(a_words[0]), .writeMask = a_words[2] };
				frontCCW = a_words[3] != 0;
				if (!utility || key.format == DXGI_FORMAT_UNKNOWN || static_cast<DXGI_FORMAT>(a_words[1]) != Targets().depth || frontCCW != input.frontCCW)
					return skip(other);
				return impl->RefractionSpec(*utility, key, Targets().depth, frontCCW);
			}
			// Every draw family of the session is built, whether a list has it or not.
			if (a_tag.starts_with(kDrawFamilyPipelineTagPrefix))
				return std::nullopt;
			PipelineKey key{};
			TargetFormats lineTargets = Targets();
			if (!Impl::MainFromManifest(a_tag, a_words, key, lineTargets, frontCCW))
				return skip(malformed);
			if (!(lineTargets == Targets()) || frontCCW != input.frontCCW || !impl->MainInputsIn(input, key))
				return skip(other);
			// The world map's come first, since opening the map asks for all of them at once.
			auto spec = impl->MainSpec(input, key);
			if (KeyFamily(key.rasterFlags) == Api::ProgramFamily::Count && (key.passDescriptor & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::WorldMap))) {
				job->specs.push_back(std::move(spec));
				return std::nullopt;
			}
			return spec;
		};
		std::vector<Spec> others;
		for (const auto& [tag, tagLines] : StartupPipelineLines(job->sources))
			for (const auto& words : tagLines)
				if (auto spec = specOf(tag, words))
					others.push_back(std::move(*spec));
		if (input.frontCCW)
			for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
				if (familySource[f])
					others.push_back(impl->FamilySpec(input, *familySource[f], static_cast<Api::DrawFamily>(f)));
		job->specs.insert(job->specs.end(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));
		const auto count = static_cast<std::uint32_t>(job->specs.size());
		logger::info("[DCLF] pipeline precompile: {} pipelines queued ({}){}{}", count, job->sources,
			job->otherTargets ? fmt::format(", {} for other targets or features skipped", job->otherTargets) : std::string(),
			malformed ? fmt::format(", {} malformed lines skipped", malformed) : std::string());
		if (!count) {
			p.ended.store(true, std::memory_order_release);
			return;
		}
		const auto stageCounts = ShaderPrograms::CountStages();
		if (std::uint32_t none = Impl::WarmUp::kNoStageBase; !p.stageBase.compare_exchange_strong(none, stageCounts.finished, std::memory_order_acq_rel))
			logger::info("[DCLF] pipeline precompile: {} of the stages asked for ahead are still to come", stageCounts.requested - stageCounts.finished);
		job->started = startedAt;
		p.total.store(count, std::memory_order_relaxed);
		p.left.store(count, std::memory_order_release);
		p.pending.store(true, std::memory_order_release);
		impl->warmUpSlot.Post(std::move(job));
		WakePipelineLane();
	}

	std::uint64_t PipelineKeyLayout()
	{
		using namespace PipelinePrecompileDetail;
		// Raise it when words change meaning in a way none of the constants below shows, such as a vertex layout's or a descriptor's bits.
		constexpr std::uint64_t kRevision = 1;
		constexpr std::uint64_t kMeaning[]{ kRevision, sizeof(PipelineKey), sizeof(ShadowPipelineKey), sizeof(ForwardPipelineKey), kMainManifestKeyWords,
			kMainManifestIdentityWords, kShadowManifestIdentityWords, kForwardManifestIdentityWords, kDrawFamilyIdentityWords,
			kRefractionIdentityWords, kLastCullMode, kRasterTwoSided, kRasterDecalGroupShift, kRasterDecalNudge, kRasterDepthBiasShift,
			kRasterBlendModeShift, kRasterAlphaToCoverage, kRasterWriteModeShift, kRasterBlendExtra, kRasterEffect, kRasterWater, kRasterParticleShader,
			kRasterSourceAlphaBlend, kRasterHairNormalFlow, kRasterLightingSpareShift, kRasterTerrainGroupShift, kRasterForward, kRasterForwardDepthTest,
			kRasterForwardDepthWrite, kRasterRefraction, kRasterRefractionFalloff, kRasterRefractionClamp, kRasterWireframe, kRasterLines, ForwardPipelineKey::kForwardTwoSided,
			ForwardPipelineKey::kForwardTreeLod, ForwardPipelineKey::kForwardLines };
		Util::Fnv1a hash;
		for (const std::uint64_t value : kMeaning)
			hash.Mix(value);
		return hash.Value();
	}

	Api::PrecompileProgress DrawPipelines::GetPrecompileProgress() const
	{
		const auto& p = impl->warmUp;
		Api::PrecompileProgress progress;
		progress.pending = p.pending.load(std::memory_order_acquire);
		progress.total = p.total.load(std::memory_order_relaxed);
		progress.finished = p.built.load(std::memory_order_relaxed) + p.failed.load(std::memory_order_relaxed) + p.leftForPlay.load(std::memory_order_relaxed);
		// The base first: a count taken after it is never below it.
		const auto base = p.stageBase.load(std::memory_order_acquire);
		if (base != Impl::WarmUp::kNoStageBase && !p.ended.load(std::memory_order_acquire) && !progress.finished) {
			const auto counts = ShaderPrograms::CountStages();
			progress.stages = counts.requested - base;
			progress.stagesFinished = counts.finished - base;
			progress.preparing = counts.finished < counts.requested;
		}
		return progress;
	}

	std::uint32_t DrawPipelines::PrecompileKeysHoldingLoads() const
	{
		return SIE::ShaderCache::Instance().backgroundCompilation.load() ? 0u : impl->warmUp.left.load(std::memory_order_acquire);
	}

	void DrawPipelines::Impl::TakeWarmUpJob()
	{
		auto job = warmUpSlot.Take();
		if (!job)
			return;
		auto& w = warmUp;
		w.pumpBusyAtStart = BuildPumpBusyNanoseconds();
		for (auto& spec : job->specs)
			if (!AddWarmUp(std::move(spec)))
				w.leftForPlay.fetch_add(1, std::memory_order_relaxed);
		w.job = std::move(job);
	}

	bool DrawPipelines::Impl::AddWarmUp(PipelineSpec a_spec)
	{
		if (!lane.known.insert(a_spec.line).second)
			return false;
		const auto line = a_spec.line;
		warmUp.builds.emplace(line, WarmUp::Build{ .spec = std::move(a_spec) });
		StartWarmUp(line);
		return true;
	}

	void DrawPipelines::Impl::StartWarmUp(const PipelineLine& a_line)
	{
		auto& w = warmUp;
		const auto found = w.builds.find(a_line);
		if (found == w.builds.end() || found->second.taken)
			return;  // play took it
		auto& build = found->second;
		if (!build.spec.error.empty())
			return FailWarmUp(a_line, build.spec.error);
		ProgramList programs;
		ProgramFailure failure;
		const auto missing = FindPrograms(build.spec, programs, failure);
		if (failure.failed)
			return FailWarmUp(a_line, ProgramFailureReason(failure));
		if (missing) {
			w.programWaiters[*missing].push_back(a_line);
			return;
		}
		build.taken = std::make_shared<std::atomic<bool>>(false);
		org::services::BuildPipeline(
			[taken = build.taken](std::function<void()> a_task) {
				return BuildSubmitter(BuildKind::Background)([taken, task = std::move(a_task)] {
					if (!taken->exchange(true, std::memory_order_acq_rel))
						task();
				});
			},
			[build = std::move(build.spec.build), programs = std::move(programs)] { return build(programs); },
			[completions = completions, line = a_line](org::services::LiveBuild a_built) {
				completions->warmUps.Push({ line, std::move(a_built) });
				WakePipelineLane();
			});
	}

	void DrawPipelines::Impl::RestartWarmUps()
	{
		warmUp.programWaiters.clear();
		std::vector<PipelineLine> waiting;
		for (const auto& [line, build] : warmUp.builds)
			if (!build.taken)
				waiting.push_back(line);
		for (const auto& line : waiting)
			StartWarmUp(line);
	}

	void DrawPipelines::Impl::FailWarmUp(const PipelineLine& a_line, std::string_view a_why)
	{
		// After a hot reload the cause may be an edit in progress, so the lists for the next start keep it.
		if (!ShaderPrograms::SourcesReloaded()) {
			PipelineManifest().Forget(a_line.tag, a_line.words);
			// The shipped manifest may list it too, so the next start must know not to try it.
			UnbuildablePipelines().Record(a_line.tag, a_line.words);
		}
		warmUp.failed.fetch_add(1, std::memory_order_relaxed);
		const auto found = warmUp.builds.find(a_line);
		logger::warn("[DCLF] pipeline precompile: {} failed: {}; left out of the next startup, built again if the scene asks for it", found->second.spec.what, a_why);
		warmUp.builds.erase(found);
	}

	bool DrawPipelines::Impl::TakeFinishedWarmUps()
	{
		bool awaited = false;
		completions->warmUps.Drain([&](WarmUpDone&& a_done) {
			const auto found = warmUp.builds.find(a_done.line);
			awaited = awaited || found->second.awaited;
			if (!a_done.build.payload)
				return FailWarmUp(a_done.line, a_done.build.error);
			// The caches have it now. The pipeline, which no GPU work ever saw, goes.
			NoteBuild(a_done.build, a_done.line);
			warmUp.built.fetch_add(1, std::memory_order_relaxed);
			warmUp.builds.erase(found);
		});
		return awaited;
	}

	bool DrawPipelines::Impl::WaitsForWarmUp(const PipelineLine& a_line)
	{
		const auto found = warmUp.builds.find(a_line);
		if (found == warmUp.builds.end())
			return false;
		auto& build = found->second;
		if (build.taken && build.taken->exchange(true, std::memory_order_acq_rel)) {
			build.awaited = true;
			return true;
		}
		warmUp.leftForPlay.fetch_add(1, std::memory_order_relaxed);
		warmUp.builds.erase(found);
		return false;
	}

	void DrawPipelines::Impl::UpdateWarmUp()
	{
		auto& w = warmUp;
		if (!w.job)
			return;
		w.left.store(static_cast<std::uint32_t>(w.builds.size()), std::memory_order_release);
		if (!w.builds.empty())
			return;
		const auto job = std::move(w.job);
		// The driver cache holds every pipeline built, so the next start reads them instead of compiling.
		::RenderGraph::PipelineCache::RequestSave();
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(PipelinePrecompileDetail::Clock::now() - job->started).count();
		// Builds at once on average, play's included.
		const double atOnce = ms > 0 ? static_cast<double>(BuildPumpBusyNanoseconds() - w.pumpBusyAtStart) / 1e6 / static_cast<double>(ms) : 0.0;
		logger::info("[DCLF] pipeline precompile: done in {} ms ({:.1f} builds at once on average): {} pipelines ({}{}), {} built, {} failed, {} left for play", ms, atOnce,
			w.total.load(std::memory_order_relaxed), job->sources, job->otherTargets ? fmt::format("; {} for other targets or features skipped", job->otherTargets) : std::string(),
			w.built.load(std::memory_order_relaxed), w.failed.load(std::memory_order_relaxed), w.leftForPlay.load(std::memory_order_relaxed));
		// So a session that crashes later does not compile these stages again. The save writes a large file, so not on the lane.
		(void)::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(), ::RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu,
			"DCLF startup stages", [](const org::async::TaskContext&) { Util::FinishShaderStoreBatch("DCLF pipelines"); });
		w.ended.store(true, std::memory_order_release);
		w.pending.store(false, std::memory_order_release);
	}

	std::string_view DrawPipelines::Impl::ProgramFailureReason(const ProgramFailure& a_failure)
	{
		return a_failure.compile.empty() ? "there is no shader compiler" : "its program does not compile (the compiler's messages are logged above)";
	}

	void DrawPipelines::Impl::FailProgram(const ProgramFailure& a_failure)
	{
		::RenderGraph::Fatal("DCLF shaders", a_failure.compile.empty() ? ProgramFailureReason(a_failure) : std::string_view(a_failure.compile));
	}
}
