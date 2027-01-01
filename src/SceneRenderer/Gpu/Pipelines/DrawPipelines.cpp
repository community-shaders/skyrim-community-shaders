#include "Utils/Zones.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/FrameAnchors.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "SceneRenderer/Render/Dropped.h"

namespace SceneRenderer
{
	namespace
	{
		rhi::PushConstantRangeDesc PushRange(rhi::ShaderStage a_stages, std::uint32_t a_words, std::uint32_t a_binding)
		{
			return { .visibility = a_stages, .num32BitValues = a_words, .set = 0, .binding = a_binding };
		}
	}

	DrawPipelines::Impl::EngineState DrawPipelines::Impl::EngineStateOf(const EngineStateTable& a_states, std::uint32_t a_stateBits, std::string& a_error)
	{
		EngineState state{};
		const std::uint32_t bias = RasterDepthBiasMode(a_stateBits), blendMode = RasterBlendMode(a_stateBits), writeMode = RasterWriteMode(a_stateBits);
		const std::uint32_t alphaToCoverage = (a_stateBits & kRasterAlphaToCoverage) ? 1u : 0u, extra = (a_stateBits & kRasterBlendExtra) ? 1u : 0u;
		// DCLF's main-pass draws are G-buffer draws.
		const auto* blend = EngineStateTable::BlendAt(a_states.deferred, blendMode, alphaToCoverage, writeMode, extra);
		if (!blend || bias >= a_states.depthBias.size() || !a_states.depthBias[bias].known) {
			a_error = fmt::format("there is no engine state at bias {} / blend [{}][{}][{}][{}]", bias, blendMode, alphaToCoverage, writeMode, extra);
			return state;
		}
		if (!blend->error.empty() || blend->readsBlendFactor) {
			a_error = fmt::format("blend [{}][{}][{}][{}]: {}", blendMode, alphaToCoverage, writeMode, extra, blend->error.empty() ? "it reads a blend factor" : blend->error);
			return state;
		}
		// The cull mode comes from the key.
		const auto& raster = a_states.depthBias[bias];
		state.depthBias = raster.bias;
		state.depthBiasClamp = raster.clamp;
		state.slopeScaledDepthBias = raster.slope;
		state.blend = blend->state;
		// The builds change single attachments.
		state.blend.independentBlend = true;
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
		// D3D12 layouts are root constants, with tables of the pass's views in the main ones, and only plain indirect draws exist there.
		d3d12 = ::RenderGraph::Backend::IsD3D12();
		instanceWord = ::RenderGraph::Backend::D3D12InstanceWord();

		// Without counted draws every cell draws CPU-driven.
		::IndirectCommandsFeatureInfo indirect{};
		supported = device.QueryFeatureInfo(&indirect.header) == rhi::Result::Ok && (d3d12 ? indirect.countedDraws : indirect.indirectBindings);
		if (!supported) {
			logger::warn("[DCLF] Indirect pipelines unavailable: indirect bindings {}, counted draws {} ({})", indirect.indirectBindings, indirect.countedDraws,
				d3d12 ? "D3D12 needs counted draws" : "Vulkan needs indirect bindings");
			return false;
		}
		if (d3d12)
			logger::info(
				"[DCLF] D3D12: layouts of root constants and the pass's tables; the pulled stages read their rows and the pass's frame record "
				"themselves, and only plain indirect draws are recorded");
		gpuDriven = indirect.countedDraws;
		if (!gpuDriven)
			logger::warn("[DCLF] Counted indirect draws unavailable (drawIndirectCount): every cell draws CPU-driven");
		// On descriptor buffers BasicRHI pushes only the device's push constant size (128 to 256 B) and spills the rest to memory. The draw's 96 B are
		// declared first so they stay pushed at 128 B.
		const auto draw = PushRange(rhi::ShaderStage::AllGraphics, kDrawPushWords, kRecordAddressBinding);
		const rhi::PushConstantRangeDesc pushConstants[2] = { draw, PushRange(rhi::ShaderStage::AllGraphics, kFramePushWords, kFramePushBinding) };

		// D3D12's pulled builds read everything but the pass-wide blocks themselves (FrameSource). Those are one table, register(b<ordinal>, space9),
		// with the frame record after them (Common/DCLFFrameRecord.hlsli), and the frame textures another, register(t<n>, space11).
		std::vector<rhi::LayoutBindingRange> d3d12Ranges{ FrameBlockRange(FrameSource::kBoundBlockSpace, 0, kFrameTableSlots, rhi::ShaderStage::AllGraphics, 0),
			FrameBlockRange(FrameSource::kBoundBlockSpace + 1, 0, kFrameBlocks, rhi::ShaderStage::AllGraphics, 0),
			FrameTextureRange() };
		if (::RenderGraph::Backend::BoundDrawRows())
			d3d12Ranges.push_back(BoundRowsRange());
		const auto mainRanges = d3d12 ? d3d12Ranges : MainLayoutRanges(false);
		const auto zRanges = d3d12 ? d3d12Ranges : MainLayoutRanges(true);
		logger::info("[DCLF] main layout: {} ranges, {} frame push words", mainRanges.size(), kFramePushWords);
		if (!CreateLayout(mainRanges, pushConstants, layout, "the indirect draw pipeline layout"))
			return false;
		if (!CreateLayout(zRanges, pushConstants, zLayout, "the Z-prepass's pipeline layout"))
			return false;
		if (FoliageVisibility::Supported() && !CreateFoliageLayouts(d3d12Ranges))
			return false;
		// The shadow views' draw words name the material row, the view's words the rest.
		const rhi::PushConstantRangeDesc shadowPush[2] = { draw, PushRange(rhi::ShaderStage::AllGraphics, kShadowPushWords, kFramePushBinding) };
		const auto shadowRanges = d3d12 ? std::vector<rhi::LayoutBindingRange>{} : ShadowLayoutRanges();
		return CreateLayout(shadowRanges, shadowPush, shadowLayout, "the shadow views' pipeline layout") && CreateDrawSignatures();
	}

	bool DrawPipelines::Impl::CreateLayout(std::span<const rhi::LayoutBindingRange> a_ranges, const rhi::PushConstantRangeDesc (&a_push)[2], rhi::PipelineLayoutPtr& a_out,
		std::string_view a_what)
	{
		// No input assembler, since every vertex stage pulls its attributes.
		const rhi::PipelineLayoutDesc desc{ .ranges = { a_ranges.data(), static_cast<std::uint32_t>(a_ranges.size()) },
			.pushConstants = { a_push, 2u },
			.staticSamplers = {},
			.flags = rhi::PF_None };
		if (device.CreatePipelineLayout(desc, a_out) == rhi::Result::Ok)
			return true;
		supported = false;
		logger::error("[DCLF] Indirect pipelines unavailable: could not create {} ({} push data bytes)", a_what, 4 * (a_push[0].num32BitValues + a_push[1].num32BitValues));
		return false;
	}

	bool DrawPipelines::Impl::CreateFoliageLayouts(std::span<const rhi::LayoutBindingRange> a_d3d12)
	{
		const rhi::PushConstantRangeDesc push[2] = { PushRange(rhi::ShaderStage::Compute, kDrawPushWords, kRecordAddressBinding),
			PushRange(rhi::ShaderStage::Compute, kFramePushWords, kFramePushBinding) };
		for (const bool light : { false, true }) {
			std::vector<rhi::LayoutBindingRange> ranges;
			if (d3d12) {
				ranges.assign(a_d3d12.begin(), a_d3d12.end());
				std::erase_if(ranges, [](const rhi::LayoutBindingRange& a_range) { return a_range.set == FrameSource::kBoundRowSpace; });
				for (auto& range : ranges)
					range.visibility = rhi::ShaderStage::Compute;
			} else {
				ranges = ComputeLayoutRanges(light ? rhi::ShaderStage::Pixel : rhi::ShaderStage::Vertex);
			}
			if (!CreateLayout(ranges, push, light ? foliageLightLayout : foliagePoseLayout, light ? "the foliage lighting layout" : "the foliage pose layout"))
				return false;
		}
		return true;
	}

	bool DrawPipelines::Impl::CreateDrawSignatures()
	{
		// D3D12's SV_InstanceID does not count the first instance. Below Shader Model 6.8 each plain draw also writes it into a push word the pulled
		// stages add. With 6.8 the stages add SV_StartInstanceLocation.
		rhi::IndirectArg instanceDraw[2]{};
		instanceDraw[0].kind = rhi::IndirectArgKind::Constant;
		instanceDraw[0].u.rootConstants = { 0, kDrawPushInstance, 1 };
		instanceDraw[1].kind = rhi::IndirectArgKind::DrawIndexed;
		const auto create = [&](std::span<const rhi::IndirectArg> a_args, std::uint32_t a_stride, rhi::PipelineLayoutHandle a_layout, rhi::CommandSignaturePtr& a_out) {
			rhi::CommandSignatureDesc desc{};
			desc.args = { a_args.data(), static_cast<std::uint32_t>(a_args.size()) };
			desc.byteStride = a_stride;
			return device.CreateCommandSignature(desc, a_layout, a_out) == rhi::Result::Ok;
		};
		const auto fail = [&](std::string_view a_what) {
			supported = false;
			logger::error("[DCLF] Could not create {}", a_what);
			return false;
		};
		const auto indexedDraw = instanceWord ? std::span<const rhi::IndirectArg>(instanceDraw) : std::span<const rhi::IndirectArg>(instanceDraw).last(1);
		const auto zLayoutHandle = zLayout->GetHandle();
		if (!create(indexedDraw, sizeof(DrawSequence), ShadowLayout(), shadowDrawSignature))
			return fail("the refraction's draw signature");
		// A shadow view's draw is its first instance, then its arguments. Only the instance word signature reads the first.
		if (!create(indexedDraw, Draws::kShadowDrawBytes, ShadowLayout(), shadowViewDrawSignature))
			return fail("the shadow views' draw signature");
		if (!create(indexedDraw, sizeof(DrawSequence), zLayoutHandle, zDrawSignature))
			return fail("the Z-prepass's draw signature");
		if (::RenderGraph::Backend::BoundDrawRows() && !create(BoundRowsDrawArguments(), sizeof(DrawSequence), zLayoutHandle, boundRowsDrawSignature))
			return fail("the colour draws' signature");
		rhi::IndirectArg familyDraw{};
		familyDraw.kind = rhi::IndirectArgKind::Draw;
		if (!create({ &familyDraw, 1 }, 4 * sizeof(std::uint32_t), zLayoutHandle, familyDrawSignature))
			logger::warn("[DCLF] Could not create the draw families' draw signature; the families that draw with it {}", LeftOutPhrase(true));
		// The first instance word, then the indexed draw. Without the instance word signature the draw starts past the word.
		if (!create(indexedDraw, 6 * sizeof(std::uint32_t), zLayoutHandle, familyInstanceWordIndexedSignature))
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

	bool DrawPipelines::GpuDriven() const
	{
		return Enabled() && impl->gpuDriven;
	}

	void DrawPipelines::InitTargetFormats(const TargetFormats& a_formats, DXGI_FORMAT a_taaMask)
	{
		auto describe = [](const TargetFormats& a_formats) {
			std::string text;
			for (std::uint32_t i = 0; i < a_formats.colorCount; ++i)
				text += fmt::format("{} ", static_cast<int>(a_formats.colors[i]));
			return text + fmt::format("depth {}", static_cast<int>(a_formats.depth));
		};
		if (a_formats.colorCount == 0 || a_formats.depth == DXGI_FORMAT_UNKNOWN)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the main pass's declared target formats are incomplete ({})", describe(a_formats)));
		if (HasTargetFormats()) {
			if (!(a_formats == targets) || a_taaMask != impl->taaMaskFormat)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the main pass's target formats changed ({} -> {}); they are fixed for the session",
															   describe(targets), describe(a_formats)));
			return;
		}
		targets = impl->renderInput.targets = a_formats;
		impl->taaMaskFormat = a_taaMask;
		logger::info("[DCLF] Main pass target formats: {}, TAA mask {}", describe(targets), static_cast<int>(a_taaMask));
		if (!Enabled())
			return;
		impl->stagesKnown.store(true, std::memory_order_release);
		impl->PostInput();
	}

	std::shared_ptr<const PipelineCatalog> DrawPipelines::TakeCatalog()
	{
		return std::shared_ptr<const PipelineCatalog>(impl->catalogSlot.Take());
	}

	DrawPipelines::Stats DrawPipelines::GetStats() const
	{
		const auto& l = impl->lane;
		Stats result;
		result.main = l.counters.Read();
		result.shadow = l.shadow.counters.Read();
		result.forward = l.own.forwardCounters.Read();
		for (std::size_t f = 0; f < kDrawFamilyLanes; ++f)
			result.drawFamilies[f] = l.own.familyCounters[f].Read();
		for (std::size_t f = 0; f < Extensions::kProgramFamilies; ++f)
			result.families[f] = l.programFamilyCounters[f].Read();
		result.resident = l.resident.load(std::memory_order_relaxed);
		result.buildsInFlight = Impl::buildsInFlight.load(std::memory_order_relaxed);
		result.playBuildsFinished = Impl::buildsFinished.load(std::memory_order_relaxed);
		result.waits = l.waits.load(std::memory_order_relaxed);
		result.waitLongestMs = static_cast<double>(l.longestWaitMicros.load(std::memory_order_relaxed)) / 1000.0;
		return result;
	}

	void DrawPipelines::Impl::DrainLaneThunk()
	{
		DrawPipelines::Get().impl->DrainLane();
	}

	std::shared_ptr<const DrawPipelines::Impl::Live> DrawPipelines::Impl::MakeLive(std::string a_id, const RE::BSShader& a_shader, std::vector<ProgramId> a_ids,
		const ProgramList& a_programs, BuildPayload a_build)
	{
		const auto fingerprintOf = [](const ProgramList& a_list) {
			std::uint64_t fingerprint = 0;
			for (const auto& program : a_list)
				fingerprint = (fingerprint ^ program->fingerprint) * 0x100000001b3ull;
			return fingerprint;
		};
		auto live = std::make_shared<Live>();
		live->desc.id = std::move(a_id);
		live->desc.sources = { ShaderPrograms::SourcePathOf(a_shader) };
		live->desc.rebuild = [shader = &a_shader, ids = std::move(a_ids), build = std::move(a_build), fingerprintOf](const org::services::LiveRebuildRequest& a_request, org::services::LiveRebuildDone a_done) {
			auto rebuilt = [a_request, build, fingerprintOf, a_done = std::move(a_done)](ProgramList a_rebuilt, std::string a_error) {
				if (a_rebuilt.empty())
					return a_done({ .error = std::move(a_error) });
				const std::uint64_t fingerprint = fingerprintOf(a_rebuilt);
				if (fingerprint == a_request.fingerprint && !a_request.force)
					return a_done({ .fingerprint = fingerprint });
				// The last compile may have completed on any thread.
				auto task = [a_request, a_rebuilt, build, a_done, fingerprint] {
					if (a_request.Superseded())
						return a_done({ .error = "superseded by a newer reload" });
					try {
						a_done({ .payload = build(a_rebuilt), .fingerprint = fingerprint });
					} catch (const std::exception& e) {
						a_done({ .error = e.what() });
					}
				};
				if (!BuildSubmitter(BuildKind::Reload)(task))
					task();
			};
			ShaderPrograms::Get().Rebuild(ids, *shader, { std::move(rebuilt), a_request.superseded });
		};
		live->fingerprint = fingerprintOf(a_programs);
		live->builtFor = std::numeric_limits<std::uint64_t>::max();
		for (const auto& program : a_programs)
			live->builtFor = std::min(live->builtFor, program->sourcesGeneration);
		return live;
	}

	void DrawPipelines::Impl::DrainLane()
	{
		DCLF_ZONE("CS.DCLF.PipelineLane");
		auto& l = lane;
		const auto request = [&](const auto& a_key) { TryRequest(a_key); };
		bool inputsChanged = TakeFinishedWarmUps();
		if (auto input = inputSlot.Take()) {
			l.input = std::shared_ptr<const FrameInput>(std::move(input));
			inputsChanged = true;
			l.dirty = true;  // the catalog names the shadow format and the forward targets
		}
		inputsChanged = TakeDrawFamilySources() || inputsChanged;
		// A shader reload began: keys parked on a program and failed keys are requested again.
		if (ShaderPrograms::Get().FollowSources()) {
			RetryAfterSourcesMoved();
			inputsChanged = true;
		}
		TakeUsedKeys();
		TakeUsedShadowKeys();
		TakeUsedOwnKeys();
		TakeWarmUpJob();
		TakeWarmRequests();
		if (inputsChanged)
			ForEachFamily([&](auto& a_family) { a_family.RetryBlocked(request); });
		// Loop until none, since a program whose stages are there already is finished when it is asked for.
		auto& finished = l.finishedPrograms;
		for (;;) {
			finished.clear();
			ShaderPrograms::Get().UpdateLane(finished);
			if (finished.empty())
				break;
			for (const auto& program : finished) {
				ForEachFamily([&](auto& a_family) { a_family.RetryProgram(program, request); });
				if (const auto waiting = warmUp.programWaiters.find(program); waiting != warmUp.programWaiters.end()) {
					const auto lines = std::move(waiting->second);
					warmUp.programWaiters.erase(waiting);
					for (const auto& line : lines)
						StartWarmUp(line);
				}
			}
		}
		// Before this pass's admissions publish the sets.
		AdoptLivePipelines();
		AdmitLane();
		AdmitShadow();
		AdmitOwn();
		ForEachFamily([&](auto& a_family) { a_family.RetryRefused(request); });
		UpdateWarmUp();
		if (std::exchange(l.dirty, false)) {
			PublishCatalog();
			WakeScenePass(SceneWake::Catalog);
		}
		l.versions.FreeUnheld();
		l.shadow.versions.FreeUnheld();
	}

	void DrawPipelines::Impl::RetryAfterSourcesMoved()
	{
		auto& l = lane;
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
		const std::size_t main = unpark(l), shadow = unpark(l.shadow), own = unpark(l.own);
		l.usedSince.clear();
		RestartWarmUps();
		if (main || shadow || own)
			logger::info("[DCLF] pipeline lane: the shader sources moved; {} main, {} shadow and {} other keys waiting on a program or failed are requested again", main, shadow, own);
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
		const std::uint32_t main = l.set.Adopt(), shadow = l.shadow.set.Adopt();
		std::uint32_t others = 0;
		for (auto& [key, entry] : l.own.entries)
			others += entry.Adopt() ? 1u : 0u;
		// A new pipeline may now defer depth or share a depth pipeline, so the Z groups are rebuilt.
		if (main)
			ReindexMainSet();
		if (shadow)
			++l.shadow.versions.serial;
		if (others)
			++l.versions.serial;
		if (!main && !shadow && !others)
			return;
		l.dirty = true;
		logger::info(
			"[DCLF] pipeline lane: registry generation {}: {} main, {} shadow and {} forward, draw family and refraction pipelines swapped in; the "
			"catalog is published again with them",
			registryGeneration, main, shadow, others);
	}

	void DrawPipelines::Impl::PublishCatalog()
	{
		auto& l = lane;
		auto catalog = std::make_unique<PipelineCatalog>();
		catalog->entries.reserve(l.entries.size());
		for (const auto& [key, entry] : l.entries) {
			catalog->entries.emplace(key, PipelineCatalog::Entry{ entry.setIndex, entry.failed, entry.Built() ? l.set.At(entry.setIndex)->reflection : nullptr });
		}
		catalog->revision = ++l.revision;
		catalog->setVersion = l.versions.Current([&] {
			auto version = std::make_shared<SetVersion>();
			version->pipelines = l.set.Payloads();
			version->zGroupOf = l.zGroupOf;
			version->zGroupFirst = l.zGroupFirst;
			for (const auto& [key, entry] : l.own.entries)
				if (entry.built)
					version->others.push_back(entry.built);
			return version;
		});
		auto& s = l.shadow;
		catalog->shadowEntries = s.entries;
		catalog->shadowFormat = l.input ? l.input->shadowFormat : DXGI_FORMAT_UNKNOWN;
		catalog->occlusionFormat = l.input ? l.input->occlusionFormat : DXGI_FORMAT_UNKNOWN;
		catalog->shadowSetVersion = s.versions.Current([&] {
			auto version = std::make_shared<ShadowSetVersion>();
			version->pipelines = s.set.Payloads();
			for (std::size_t i = 0; i < version->pipelines.size(); ++i) {
				const auto* built = s.set.At(i);
				version->handles.push_back(built ? built->pipelines[kColorVariant]->GetHandle() : rhi::PipelineHandle{});
				version->discards.push_back(built && built->discards ? 1 : 0);
			}
			return version;
		});
		catalog->shadowReleases = s.releases;
		for (const auto& [key, entry] : l.own.entries) {
			if (!l.own.used.contains(key))
				continue;  // a failed one's verdict is kept
			switch (key.kind) {
			case OwnKey::Kind::Forward:
				catalog->forwardEntries.emplace(key.forward, PipelineCatalog::ForwardEntry{ entry.built, entry.failed });
				break;
			case OwnKey::Kind::DrawFamily:
				catalog->families[key.which] = { entry.built, entry.failed };
				break;
			case OwnKey::Kind::Refraction:
				(key.which ? catalog->refractionLines : catalog->refraction) = { entry.built, entry.built ? key.format : DXGI_FORMAT_UNKNOWN, entry.failed };
				break;
			}
		}
		// A recording draws the line lists only with the triangles' pipeline.
		if (!catalog->refraction.pipeline)
			catalog->refractionLines.pipeline = {};
		catalog->refractionLines.failed |= catalog->refraction.failed;
		catalog->viewTargets = l.input ? l.input->viewTargets : decltype(catalog->viewTargets){};
		catalogSlot.Post(std::move(catalog));
	}

	void DrawPipelines::CaptureInputs()
	{
		if (Enabled() && impl->ReadInputs())
			impl->PostInput();
	}

	bool DrawPipelines::Impl::ReadInputs()
	{
		bool changed = false;
		auto& input = renderInput;
		if (!input.states) {
			input.states = ReadEngineStateTable();
			input.frontCCW = input.states->frontCCW;
			changed = true;
		}
		auto* lighting = EngineShaders::Lighting();
		if (!lighting && !input.lighting) {
			static const REL::Relocation<RE::BSShader**> lightingShader{ REL::Offset(SceneRenderer::Engine::Address::kLightingShader) };
			if (auto* shader = *lightingShader.get(); shader && shader->shaderType.get() == RE::BSShader::Type::Lighting)
				lighting = shader;
		}
		if (lighting && lighting != input.lighting) {
			input.lighting = lighting;
			changed = true;
		}
		for (std::size_t f = 0; f < Extensions::kProgramFamilies; ++f)
			if (const void* source = Extensions::ProgramFamilies()[f].programSource(); source && source != input.familySource[f]) {
				input.familySource[f] = source;
				changed = true;
			}
		return ReadDeferredTargets() || changed;
	}

	DrawPipelines::Impl::DeferredEngineState DrawPipelines::Impl::DeferredStateOf(const EngineStateTable& a_states, const Api::DeferredRangeState& a_state, std::string& a_error)
	{
		DeferredEngineState out;
		const auto* blend = EngineStateTable::BlendAt(a_states.forward, a_state.blendMode, a_state.alphaToCoverage, a_state.writeMode, a_state.blendExtra);
		const auto* depth = a_states.DepthStencilAt(a_state.depthMode, a_state.stencilMode);
		if (!blend || !depth || !depth->known) {
			a_error = fmt::format("no engine {} state object", !blend ? "blend" : "depth-stencil");
			return out;
		}
		if (!blend->error.empty()) {
			a_error = blend->error;
			return out;
		}
		// The mode index is the registration's arithmetic, so the engine's own mask confirms it.
		const auto& state = depth->state;
		if (a_state.stencilWriteMask && (!state.stencilEnable || state.stencilWriteMask != a_state.stencilWriteMask)) {
			a_error = fmt::format("its stencil write mask is {:#x}, not {:#x}", state.stencilEnable ? state.stencilWriteMask : 0, a_state.stencilWriteMask);
			return out;
		}
		out.blend = blend->state;
		out.depthStencil = state;
		return out;
	}

	bool DrawPipelines::Impl::ReadDeferredTargets()
	{
		bool changed = false;
		// Read until every target has one. They are the engine's targets, made once. Set 0's stand for all.
		for (std::size_t r = 0; r < Extensions::kDeferredRanges; ++r) {
			const auto& entry = Extensions::DeferredRanges()[r];
			auto& rangeTargets = renderInput.deferredTargets[r];
			if (rangeTargets.read)
				continue;
			DeferredTargets read{};
			bool formats = true;
			for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets && formats; ++i) {
				const auto target = entry.target(0, i);
				if (!target)
					break;
				read.formats[i] = target.Format();
				formats = read.formats[i] != rhi::Format::Unknown;
				read.count = i + 1;
			}
			if (!formats || !read.count)
				continue;
			// The other target sets draw with set 0's pipelines. One that does not match leaves the range's keys undrawn.
			bool sameSets = true;
			for (std::uint32_t v = 1; v < entry.variants && sameSets; ++v)
				for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets && sameSets; ++i) {
					const auto target = entry.target(v, i);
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
		return changed;
	}
}
