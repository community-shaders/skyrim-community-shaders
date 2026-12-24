// The main set: Z-prepass and colour pipelines for Lighting and program family keys, from request to the indirect state epochs bind.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "Utils/Zones.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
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
#include <bit>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/Policy.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "SceneRenderer/Render/Dropped.h"
#include "Utils/Switches.h"

namespace SceneRenderer
{
	namespace
	{
		// The focus mark pipelines' constant depth bias toward the camera, in the depth format's smallest steps.
		constexpr float kFocusMarkDepthBias = 8.0f;

		/** @brief A key's variable names: its family's material space, else Lighting's. */
		std::span<const std::string_view> VariableNames(const PipelineKey& a_key, bool a_pixel)
		{
			const auto& space = Extensions::MaterialSpaceOf(Extensions::FamilyRules(a_key.rasterFlags).kind);
			const auto names = a_pixel ? space.ps.names : space.vs.names;
			return names.empty() ? LightingNames(a_pixel) : names;
		}

		/**
		 * @brief A stage's constant table from its modules, as ShaderCache's ReflectConstantBuffers builds it.
		 * Lighting.hlsl places every member with packoffset, so a variable has one offset across builds. Pulled stages declare no blocks.
		 */
		std::vector<std::uint8_t> ConstantTableOf(std::initializer_list<const SpirvReflection*> a_modules, bool a_pixel, const PipelineKey& a_key)
		{
			static std::atomic<std::uint32_t> logged{ 0 };
			const auto names = VariableNames(a_key, a_pixel);
			std::vector<std::uint8_t> table(names.size(), 0);
			std::vector<std::uint8_t> found(names.size(), 0);
			for (const auto* module : a_modules) {
				for (const auto& member : module->blockMembers) {
					if (member.block != "PerTechnique" && member.block != "PerMaterial" && member.block != "PerGeometry")
						continue;
					const auto it = std::find(names.begin(), names.end(), member.name);
					if (it == names.end()) {
						if (logged.fetch_add(1, std::memory_order_relaxed) < kMaxLoggedFailures)
							logger::warn("[DCLF] Constant tables: {} {} member {} is no Lighting variable (VS {:08X} PS {:08X}); left out", a_pixel ? "PS" : "VS",
								member.block, member.name, a_key.vertexDescriptor, a_key.pixelDescriptor);
						continue;
					}
					const auto variable = static_cast<std::size_t>(it - names.begin());
					const std::uint32_t offset = member.offset / 4;
					if (offset > std::numeric_limits<std::uint8_t>::max() || (found[variable] && table[variable] != offset)) {
						if (logged.fetch_add(1, std::memory_order_relaxed) < kMaxLoggedFailures)
							logger::error("[DCLF] Constant tables: {} {} at float {} ({}) cannot be a table entry (VS {:08X} PS {:08X})", a_pixel ? "PS" : "VS", member.name,
								offset, found[variable] ? fmt::format("another stage has it at {}", table[variable]) : std::string("beyond 255"), a_key.vertexDescriptor,
								a_key.pixelDescriptor);
						continue;
					}
					table[variable] = static_cast<std::uint8_t>(offset);
					found[variable] = 1;
				}
			}
			return table;
		}
	}

	inline namespace DrawPipelinesDetail
	{
		// Pass-wide blocks come from the pass's block table, b0/b1/b2/b4 from the draw's pushed addresses, the rest from the frame record.
		std::vector<rhi::LayoutBindingRange> MainLayoutRanges(bool a_pulled)
		{
			// A pulled draw reads its rows itself, so it gets no row ranges.
			auto fromRow = [](rhi::LayoutBindingRange a_range) { return RangeFrom(a_range, 0, kDrawPushPipelineRow); };
			auto rowBlockWord = [](std::uint32_t a_register, bool a_pixel) {
				switch (a_register) {
				case 0:
					return a_pixel ? kDrawPushTechniquePS : kDrawPushPipelineRow;
				case 1:
					return a_pixel ? kDrawPushMaterialPS : kDrawPushMaterialRow;
				case 2:
					return a_pixel ? kDrawPushGeometryPS : kDrawPushGeometryVS;
				default:
					return kDrawPushPermutation;
				}
			};
			std::vector<rhi::LayoutBindingRange> mainRanges;
			std::uint32_t block = 0;
			for (const bool pixel : { false, true }) {
				const std::uint32_t mask = pixel ? kFramePushPS : kFramePushVS;
				const auto stage = pixel ? rhi::ShaderStage::Pixel : rhi::ShaderStage::Vertex;
				const std::size_t frame = pixel ? offsetof(DrawBindings, pixelConstants) : offsetof(DrawBindings, vertexConstants);
				for (std::uint32_t r = 0; r < kConstantBufferRegisters; ++r) {
					const std::uint32_t b = kBindingShiftB + r;
					const auto address = rhi::LayoutRangeSource::IndirectAddress;
					if ((mask >> r) & 1) {
						// A descriptor of the pass's block table, not a pushed address, since address-sourced blocks lower to raw pointer loads.
						mainRanges.push_back(FrameBlockRange(0, b, 1, stage, block++));
					} else if (r <= 2 || r == 4) {
						if (!a_pulled)
							mainRanges.push_back(PushedRange(b, stage, 0, rowBlockWord(r, pixel)));
					} else {
						mainRanges.push_back(FromFrameRecord(LayoutRange(b, 1, stage, address, frame + 8 * std::size_t{ r })));
					}
				}
			}
			// t0-t15 and the features' textures come from the material row, except the shadow mask t14 from the pipeline row. The rest from the frame record.
			const auto index = rhi::LayoutRangeSource::IndirectIndex;
			const auto pixelStage = rhi::ShaderStage::Pixel;
			for (std::uint32_t t = 0; t < kPixelTextureSlots; ++t) {
				if (a_pulled) {
					continue;
				} else if (t == kShadowMaskSlot) {
					mainRanges.push_back(fromRow(LayoutRange(kBindingShiftT + t, 1, pixelStage, index, kPipelineRowHeader + offsetof(PipelineRowHeader, shadowMask))));
					mainRanges.push_back(fromRow(LayoutRange(kBindingShiftS + t, 1, pixelStage, index, kPipelineRowHeader + offsetof(PipelineRowHeader, shadowMaskSampler), true)));
				} else {
					mainRanges.push_back(FromMaterialRow(LayoutRange(kBindingShiftT + t, 1, pixelStage, index, kMaterialRowHeader + offsetof(MaterialRowHeader, textures) + 4 * std::size_t{ t })));
					mainRanges.push_back(FromMaterialRow(LayoutRange(kBindingShiftS + t, 1, pixelStage, index, kMaterialRowHeader + offsetof(MaterialRowHeader, samplers) + 4 * std::size_t{ t }, true)));
				}
			}
			std::uint32_t first = kPixelTextureSlots;
			// The feature slots' registers ascend, as the ranges between them need.
			const std::uint32_t featureTextures = Extensions::FeatureTextureCount();
			for (std::uint32_t f = 0; f < featureTextures; ++f) {
				const std::uint32_t t = Extensions::FeatureTextureRegister(f);
				if (t > first)
					mainRanges.push_back(FromFrameRecord(LayoutRange(kBindingShiftT + first, t - first, pixelStage, index, offsetof(DrawBindings, textures) + 4 * std::size_t{ first })));
				if (!a_pulled)
					mainRanges.push_back(FromMaterialRow(LayoutRange(kBindingShiftT + t, 1, pixelStage, index, kMaterialRowHeader + offsetof(MaterialRowHeader, features) + 4 * std::size_t{ f })));
				first = t + 1;
			}
			mainRanges.push_back(FromFrameRecord(LayoutRange(kBindingShiftT + first, kTextureRegisters - first, pixelStage, index, offsetof(DrawBindings, textures) + 4 * std::size_t{ first })));
			mainRanges.push_back(FromFrameRecord(LayoutRange(kVertexTextureBinding, kVertexTextureCount, rhi::ShaderStage::Vertex, index,
				offsetof(DrawBindings, textures) + 4 * std::size_t{ kVertexTextureFirst })));
			for (std::uint32_t t = 0; t < kVertexTextureFirst; ++t)
				if (Extensions::VertexFrameTexture(t))
					mainRanges.push_back(FromFrameRecord(LayoutRange(kBindingShiftT + t, 1, rhi::ShaderStage::Vertex, index, offsetof(DrawBindings, textures) + 4 * std::size_t{ t })));
			return mainRanges;
		}
	}

	void DrawPipelines::PostUsedKeys(std::unique_ptr<UsedPipelineKeys> a_keys)
	{
		impl->usedSlot.Post(std::move(a_keys));
		WakePipelineLane();
	}

	void DrawPipelines::WarmLighting(const PipelineKey& a_key)
	{
		impl->completions->warmRequests.Push(a_key);
		WakePipelineLane();
	}

	void DrawPipelines::RequestCode(std::shared_ptr<PipelineCodeRequest> a_request)
	{
		impl->completions->codeRequests.Push(std::move(a_request));
		WakePipelineLane();
	}

	std::string DrawPipelines::Impl::NearestKey(const PipelineKey& a_key) const
	{
		const PipelineKey* nearest = nullptr;
		KeyDifference best;
		for (const auto& [key, entry] : lane.entries) {
			if (key == a_key)
				continue;
			KeyDifference difference;
			difference.Field("vertex", key.vertexDescriptor, a_key.vertexDescriptor);
			difference.Field("pixel", key.pixelDescriptor, a_key.pixelDescriptor);
			difference.Field("pass", key.passDescriptor, a_key.passDescriptor);
			difference.Field("raster", key.rasterFlags, a_key.rasterFlags);
			difference.Field("vertex layout", key.vertexLayout, a_key.vertexLayout);
			difference.Field("runtime vertex", key.runtimeVertex, a_key.runtimeVertex);
			difference.Field("runtime pixel", key.runtimePixel, a_key.runtimePixel);
			if (!nearest || difference.bits < best.bits) {
				nearest = &key;
				best = std::move(difference);
			}
		}
		if (!nearest)
			return std::string("the first pipeline");
		return fmt::format("nearest requested pipeline differs in {}", best.fields);
	}

	void DrawPipelines::Impl::TryRequest(const PipelineKey& a_key)
	{
		auto& l = lane;
		if (l.entries.contains(a_key))
			return;  // requested, or failed for good
		// A key parked before its last scene user left is not built for nobody. The next scene use asks again.
		if (!l.used.contains(a_key) && !precompile.main.contains(a_key) && !l.warming.contains(a_key) && SceneResidency()) {
			l.asked.erase(a_key);
			return;
		}
		const auto* input = l.input.get();
		const auto family = KeyFamily(a_key.rasterFlags);
		const bool member = family != Api::ProgramFamily::Count;
		const auto f = static_cast<std::size_t>(family);
		if (!input || !input->lighting || (member && !input->familySource[f]) || input->targets.colorCount == 0 || input->targets.depth == DXGI_FORMAT_UNKNOWN ||
			!input->frontCCW || !input->states || !layout || !zLayout) {
			l.blocked.push_back(a_key);
			return;
		}
		const auto asked = l.asked.find(a_key);
		const std::uint32_t slot = asked != l.asked.end() ? asked->second : ~0u;
		if (member && Extensions::FamilyRules(a_key.rasterFlags).deferredRanges)
			return TryRequestDeferred(a_key, slot);
		// A build here is one the precompile missed. Each is logged with its key, slot and nearest relative to find the gap.
		// The startup pipeline step's keys are not: they build before play. Nor is a key built before and released: it comes back
		// from warm caches.
		const bool startup = precompile.main.contains(a_key);
		const bool warmed = l.warmed.contains(a_key);
		std::uint8_t onDemand = 0;
		ProgramFailure programFailed;
		const auto* shader = member ? static_cast<const RE::BSShader*>(input->familySource[f]) : input->lighting;
		const auto program = member ? ShaderPrograms::Get().FindFamily(family, a_key, *shader, &programFailed) :
		                              ShaderPrograms::Get().Find(a_key, *input->lighting, &onDemand, &programFailed);
		if (onDemand && startup)
			++precompile.stageCompiles;
		else if (onDemand)
			logger::warn("[DCLF] on-demand SPIR-V compile: Lighting {} that no precompile requested ({}), for pipeline slot {}: {}", ShaderPrograms::OnDemandStages(onDemand),
				SIE::ShaderCache::Instance().IsCompiling() ? "Community Shaders' compile workers still busy" : "Community Shaders' compile workers idle", slot,
				DescribeKey(a_key));
		const auto manifestTag = MainManifestTag(a_key);
		auto manifestIdentity = MainManifestIdentity(a_key, input->targets, *input->frontCCW);
		const auto fail = [&] {
			l.FailForGood(a_key);
			l.dirty = true;
			if (member)
				l.programFamilyCounters[f].failed.fetch_add(1, std::memory_order_relaxed);
			PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
		};
		if (programFailed.failed) {
			if (StartupOnly(a_key))
				return ForgetStartupKey(a_key, ProgramFailureReason(programFailed));
			RequireCompiled(programFailed);
			// Its objects stay native until a shader reload makes its program again.
			return fail();
		}
		if (!program) {
			l.programWaiters[member ? ShaderPrograms::Get().FamilyProgramId(family, a_key) : ShaderPrograms::Get().LightingProgramId(a_key)].push_back(a_key);
			return;
		}
		if (l.Full()) {
			l.blocked.push_back(a_key);
			return;
		}
		// Ask for the engine state once and park the key until the reply. An inexpressible state keeps its objects native.
		const auto& states = *input->states;
		auto stateOf = [&](std::uint32_t a_bits) -> const EngineState* {
			if (const auto it = states.find(a_bits); it != states.end())
				return &it->second;
			// The pipeline manifest's state, until the render thread reads the live one to check it against.
			if (const auto it = precompile.recordedStates.find(a_bits); it != precompile.recordedStates.end()) {
				precompile.recordedUse[a_key] = a_bits;
				return &it->second;
			}
			if (l.statesAsked.insert(a_bits).second)
				completions->stateRequests.Push(a_bits);
			l.blocked.push_back(a_key);
			return nullptr;
		};
		bool blendOnly = false;
		const std::uint32_t stateBits = EngineStateBitsOf(a_key, blendOnly);
		const auto* found = stateOf(stateBits);
		if (!found)
			return;
		if (!found->valid) {
			// The state is read once, so no later input changes this. The render thread logged why it cannot be built.
			if (StartupOnly(a_key))
				return ForgetStartupKey(a_key, fmt::format("the engine's state {:05X} cannot be built", stateBits));
			l.counters.failed.fetch_add(1, std::memory_order_relaxed);
			if (l.loggedFailures++ < kMaxLoggedFailures)
				logger::warn("[DCLF] pipeline {}: its objects {}: the engine's state {:05X} cannot be built", DescribeKey(a_key), LeftOutPhrase(true), stateBits);
			return fail();
		}
		EngineState state{};
		if (blendOnly) {
			state.blend = found->blend;
			state.blendOnly = true;
		} else {
			state = *found;
		}
		// The engine state as read, for the manifest line.
		auto manifestInputs = EngineStateWords(stateBits, *found);
		const auto& inputTargets = input->targets;
		const std::string id = fmt::format("dclf.{}.{:08X}.{:08X}.{:08X}.{:X}.{:016X}", member ? std::string_view(Extensions::ProgramFamilyOf(family).keyName) : std::string_view("lighting"),
			a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.passDescriptor, a_key.rasterFlags, a_key.vertexLayout);
		// The same build serves the lane's program and a hot reload's.
		const auto build = [device = device, layout = layout->GetHandle(), zLayout = zLayout->GetHandle(), key = a_key, formats = inputTargets, state,
							   frontCCW = *input->frontCCW](const ShaderPrograms::Program& a_program) {
			return Build(device, layout, zLayout, key, &a_program, formats, state, frontCCW);
		};
		auto live = MakeLive(id, ShaderPrograms::SourcePathOf(*shader), *program, [family, member, key = a_key, shader](ShaderPrograms::Rebuilt<ShaderPrograms::Program> a_done) {
			if (member)
				ShaderPrograms::Get().RebuildFamily(family, key, *shader, std::move(a_done));
			else
				ShaderPrograms::Get().RebuildLighting(key, *shader, std::move(a_done));
		}, build);
		l.entries.try_emplace(a_key);
		static const bool s_keepBuilds = ::Switches::On("CS_INTEL_GPU_CAPTURE");
		if (s_keepBuilds)
			l.codeBuilds.insert_or_assign(a_key, [build, program] { return build(*program); });
		// A built key is listed in the pipeline manifest for the next startup, and a failed one is dropped from it. An expanded key
		// is listed only once it is built and play asked for it (PromoteExpanded).
		// The startup step's build queues behind play's until play asks for its key.
		std::shared_ptr<BackgroundBuild> background;
		if (startup && !precompile.playAskedMain.contains(a_key))
			precompile.backgroundMain.insert_or_assign(a_key, background = std::make_shared<BackgroundBuild>());
		auto done = [completions = completions, key = a_key, generation = l.generation, live = std::move(live), manifestTag, manifestIdentity = std::move(manifestIdentity),
						manifestInputs = std::move(manifestInputs), expanded = precompile.expandedMain.contains(a_key)](Artifact a_artifact) {
			if (!a_artifact)
				PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
			else if (!expanded)
				PipelineManifest::Get().Record(manifestTag, manifestIdentity, manifestInputs);
			completions->main.Push({ key, generation, a_artifact, live });
			WakePipelineLane();
		};
		// CS_DCLF_COLD_REFRACTION_MS starts a refraction key's build late, as a cold SPIR-V compile would finish late. Its own
		// thread waits, so the build workers stay free. Only play's builds take it, so none of these has a background handle.
		if (const std::uint32_t coldMs = !startup && !member && RasterRefraction(a_key.rasterFlags) ? precompile.coldRefractionMs : 0u) {
			std::thread([build, program, done = std::move(done), coldMs]() mutable {
				std::this_thread::sleep_for(std::chrono::milliseconds(coldMs));
				RequestBuild([build, program] { return build(*program); }, std::move(done));
			}).detach();
		} else {
			RequestBuild([build, program] { return build(*program); }, std::move(done), std::move(background));
		}
		l.counters.requested.fetch_add(1, std::memory_order_relaxed);
		if (member)
			l.programFamilyCounters[f].requested.fetch_add(1, std::memory_order_relaxed);
		if (!startup && !warmed)
			LogOnDemandBuild(a_key, family, slot);
	}

	void DrawPipelines::Impl::LogOnDemandBuild(const PipelineKey& a_key, Api::ProgramFamily a_family, std::uint32_t a_slot) const
	{
		logger::warn("[DCLF] on-demand pipeline build: {} pipeline slot {}: {}; {}",
			a_family != Api::ProgramFamily::Count ? std::string_view(Extensions::ProgramFamilyOf(a_family).name) : std::string_view("Lighting"), a_slot, DescribeKey(a_key),
			NearestKey(a_key));
	}

	void DrawPipelines::Impl::AdmitLane()
	{
		auto& l = lane;
		// Admitted in completion order. One from an earlier generation is dropped.
		completions->main.Drain([&](MainDone&& a_done) {
			if (a_done.generation != l.generation)
				return;
			const auto& key = a_done.key;
			const auto& artifact = a_done.artifact;
			const auto found = l.entries.find(key);
			if (found == l.entries.end())
				return;
			auto& entry = found->second;
			// A key released while building and asked for again builds twice. The first build in is the one admitted.
			if (entry.slot != kNotReady)
				return;
			l.dirty = true;
			if (!artifact) {
				precompile.listWhenBuiltMain.erase(key);
				if (StartupOnly(key))
					return ForgetStartupKey(key, artifact.error);
				entry.failed = true;
				++l.failedEntries;
				l.usedSince.erase(key);
				l.counters.failed.fetch_add(1, std::memory_order_relaxed);
				const auto family = KeyFamily(key.rasterFlags);
				const bool member = family != Api::ProgramFamily::Count;
				if (member)
					l.programFamilyCounters[static_cast<std::size_t>(family)].failed.fetch_add(1, std::memory_order_relaxed);
				auto& logged = member ? l.familyLoggedFailures[static_cast<std::size_t>(family)] : l.loggedFailures;
				if (logged++ < kMaxLoggedFailures)
					logger::warn("[DCLF] Indirect pipeline {} VS {:08X} PS {:08X} layout {:016X} failed: {}",
						member ? std::string_view(Extensions::ProgramFamilyOf(family).name) : std::string_view("Lighting"), key.vertexDescriptor, key.pixelDescriptor,
						key.vertexLayout, artifact.error);
				return;
			}
			ListBuilt(precompile.listWhenBuiltMain, key);
			l.warmed.insert(key);
			l.warming.erase(key);
			// No object in the scene uses it: its build warmed the driver's caches, and the pipeline goes. No GPU work ever saw it,
			// so it is destroyed here. A scene that asks for it later builds it again from those caches.
			if (!l.used.contains(key) && SceneResidency()) {
				if (precompile.main.erase(key))
					precompile.built.fetch_add(1, std::memory_order_relaxed);
				l.entries.erase(found);
				l.asked.erase(key);
				l.residency.dropped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			const auto* built = static_cast<const Built*>(artifact.payload.get());
			std::uint32_t index;
			if (!l.freeIndices.empty()) {
				index = l.freeIndices.back();
				l.freeIndices.pop_back();
				l.setPipelines[index] = artifact.payload;
				l.setSlots[index] = RegisterLive(a_done.live, artifact.payload);
				l.usage[index] = built->usage;
				l.constantTables[index] = built->tables;
			} else {
				index = static_cast<std::uint32_t>(l.setPipelines.size());
				l.setPipelines.push_back(artifact.payload);
				l.setSlots.push_back(RegisterLive(a_done.live, artifact.payload));
				l.usage.push_back(built->usage);
				l.constantTables.push_back(built->tables);
			}
			entry.slot = index;
			IndexMainBuilt(index, *built);
			++l.setSerial;
		});
		l.residency.resident.store(ResidentMain(), std::memory_order_relaxed);
		if (l.setSerial == 0)
			return;
		const auto published = PublishAdmitted(l, l.versions, l.setSerial, "indirect pipeline sets", [&](SetVersion& a_version) {
			if (!ApplyClasses(a_version))
				return false;
			a_version.pipelines = l.setPipelines;
			a_version.zGroupOf = l.zGroupOf;
			a_version.zGroupOf.resize(l.setPipelines.size(), kNoZGroup);
			a_version.zGroupFirst = l.zGroupFirst;
			return true;
		}, [&](const PipelineKey& a_key) {
			if (const auto family = KeyFamily(a_key.rasterFlags); family != Api::ProgramFamily::Count)
				l.programFamilyCounters[static_cast<std::size_t>(family)].ready.fetch_add(1, std::memory_order_relaxed);
			if (const auto since = l.usedSince.find(a_key); since != l.usedSince.end()) {
				const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - since->second).count());
				l.usedSince.erase(since);
				auto& r = l.residency;
				r.waits.fetch_add(1, std::memory_order_relaxed);
				r.waitMicros.fetch_add(micros, std::memory_order_relaxed);
				r.waitsOver1.fetch_add(micros > 16667 ? 1u : 0u, std::memory_order_relaxed);
				r.waitsOver2.fetch_add(micros > 33333 ? 1u : 0u, std::memory_order_relaxed);
				r.waitsOver4.fetch_add(micros > 66667 ? 1u : 0u, std::memory_order_relaxed);
				if (micros > r.longestWaitMicros.load(std::memory_order_relaxed))
					r.longestWaitMicros.store(micros, std::memory_order_relaxed);
			}
		});
		if (published == Versions<SetVersion>::PublishResult::Published && DCLF::Diagnostics::Observe().parity)
			if (const auto version = l.versions.published.Load())
				if (deviceGenerated)
					CheckClasses(*version);
	}

	std::uint32_t DrawPipelines::Impl::ResidentMain() const
	{
		return static_cast<std::uint32_t>(lane.setPipelines.size() - lane.freeIndices.size());
	}

	void DrawPipelines::Impl::TakeCodeRequests()
	{
		auto& l = lane;
		completions->codeRequests.Drain([&](std::shared_ptr<PipelineCodeRequest>&& a_request) {
			for (auto& item : a_request->items) {
				const auto found = l.codeBuilds.find(item.key);
				if (found == l.codeBuilds.end()) {
					a_request->left.fetch_sub(1, std::memory_order_release);
					continue;
				}
				RequestBuild(
					[build = found->second, request = a_request, &item] {
						t_codes = &item.codes;
						const SKSE::stl::scope_exit clear([] { t_codes = nullptr; });
						return build();
					},
					[request = a_request](Artifact) { request->left.fetch_sub(1, std::memory_order_release); });
			}
		});
	}

	void DrawPipelines::Impl::TakeUsedKeys()
	{
		auto used = usedSlot.Take();
		if (!used)
			return;
		auto& l = lane;
		ankerl::unordered_dense::map<PipelineKey, std::uint32_t, PipelineKeyHash> next;
		next.reserve(used->keys.size());
		for (const auto& [key, slot] : used->keys)
			next.try_emplace(key, slot);
		std::vector<PipelineKey> left;
		for (const auto& [key, slot] : l.used)
			if (!next.contains(key))
				left.push_back(key);
		l.used = std::move(next);
		for (const auto& key : left) {
			l.usedSince.erase(key);
			if (SceneResidency())
				ReleaseMain(key);
		}
		const auto now = std::chrono::steady_clock::now();
		// Each key once while the scene uses it. A key the startup step asked for is in already; if the expander made it, play asking
		// for it lists it in the manifest.
		for (const auto& [key, slot] : l.used) {
			const auto entry = l.entries.find(key);
			if (precompile.pending.load(std::memory_order_relaxed) == false && (entry == l.entries.end() || (entry->second.index == kNotReady && !entry->second.failed)))
				l.usedSince.try_emplace(key, now);
			if (l.asked.try_emplace(key, slot).second) {
				PromoteExpanded(key);
				if (l.warmed.contains(key))
					l.residency.recreated.fetch_add(1, std::memory_order_relaxed);
				TryRequest(key);
			} else {
				PromoteExpanded(key);
				PromoteBackground(key);
			}
		}
	}

	void DrawPipelines::Impl::TakeWarmRequests()
	{
		auto& l = lane;
		// A warming key is built once and dropped unless the scene uses it by then.
		completions->warmRequests.Drain([&](PipelineKey&& a_key) {
			if (l.warmed.contains(a_key) || l.asked.contains(a_key))
				return;
			l.asked.try_emplace(a_key, ~0u);
			l.warming.insert(a_key);
			TryRequest(a_key);
		});
	}

	void DrawPipelines::Impl::ReleaseMain(const PipelineKey& a_key)
	{
		auto& l = lane;
		// Asking again requests it again.
		const auto asked = l.asked.find(a_key);
		const std::uint32_t slot = asked != l.asked.end() ? asked->second : ~0u;
		if (asked != l.asked.end())
			l.asked.erase(asked);
		const auto found = l.entries.find(a_key);
		// A failed key keeps its verdict. One still building is dropped when its build comes in. A parked one is dropped when retried.
		if (found == l.entries.end() || found->second.failed)
			return;
		const std::uint32_t index = found->second.slot;
		l.entries.erase(found);
		if (index == kNotReady)
			return;
		ReleaseIndex(index);
		l.residency.released.fetch_add(1, std::memory_order_relaxed);
		auto& releases = l.releases[a_key];
		const auto now = std::chrono::steady_clock::now();
		const std::uint32_t times = ++releases.count;
		if (times == 3) {
			l.keysReleasedThrice.fetch_add(1, std::memory_order_relaxed);
			static std::uint32_t logged = 0;
			if (logged++ < 24)
				logger::info("[DCLF] pipeline residency: {} released a third time, {:.0f} ms after the last; its slot {}", DescribeKey(a_key),
					std::chrono::duration<double, std::milli>(now - releases.last).count(), slot);
		}
		releases.last = now;
		if (times > l.mostReleases.load(std::memory_order_relaxed))
			l.mostReleases.store(times, std::memory_order_relaxed);
	}

	void DrawPipelines::Impl::ReleaseIndex(std::uint32_t a_index)
	{
		auto& l = lane;
		const auto* built = static_cast<const Built*>(l.setPipelines[a_index].get());
		if (a_index < l.classOf.size() && l.classOf[a_index] != kNoSetClass) {
			const std::uint32_t c = l.classOf[a_index] >> kSetClassShift, position = l.classOf[a_index] & kSetClassIndexMask;
			l.classMembers[c][position] = kFreeMember;
			l.classFree[c].push_back(position);
			l.classOf[a_index] = kNoSetClass;
		}
		if (a_index < l.zGroupOf.size() && l.zGroupOf[a_index] != kNoZGroup) {
			const std::uint32_t group = std::exchange(l.zGroupOf[a_index], kNoZGroup);
			if (--l.zGroupMembers[group] == 0) {
				l.zGroups.erase(l.zGroupKeys[group]);
				l.zGroupFirst[group] = kNoZGroup;
				l.freeZGroups.push_back(group);
				l.counters.zPipelines.fetch_sub(1, std::memory_order_relaxed);
				if (built && built->zKey.pixel == 0)
					l.counters.zDepthOnly.fetch_sub(1, std::memory_order_relaxed);
			} else if (l.zGroupFirst[group] == a_index) {
				// Every member builds the group's depth pipeline, so any other member's serves.
				const auto other = std::ranges::find(l.zGroupOf, group);
				l.zGroupFirst[group] = static_cast<std::uint32_t>(other - l.zGroupOf.begin());
			}
		}
		l.setPipelines[a_index] = {};
		l.setSlots[a_index] = {};
		l.usage[a_index] = {};
		l.constantTables[a_index] = {};
		l.freeIndices.push_back(a_index);
		++l.setSerial;
		l.dirty = true;
	}

	void DrawPipelines::Impl::IndexMainBuilt(std::uint32_t a_index, const Built& a_built)
	{
		auto& l = lane;
		const auto [group, added] = l.zGroups.try_emplace(a_built.zKey, kNoZGroup);
		if (added) {
			if (!l.freeZGroups.empty()) {
				group->second = l.freeZGroups.back();
				l.freeZGroups.pop_back();
			} else {
				group->second = static_cast<std::uint32_t>(l.zGroupFirst.size());
				l.zGroupFirst.push_back(kNoZGroup);
				l.zGroupMembers.push_back(0);
				l.zGroupKeys.emplace_back();
			}
			l.zGroupFirst[group->second] = a_index;
			l.zGroupKeys[group->second] = a_built.zKey;
			l.counters.zPipelines.fetch_add(1, std::memory_order_relaxed);
			if (a_built.zKey.pixel == 0)
				l.counters.zDepthOnly.fetch_add(1, std::memory_order_relaxed);
		}
		++l.zGroupMembers[group->second];
		if (l.zGroupOf.size() <= a_index)
			l.zGroupOf.resize(std::size_t(a_index) + 1, kNoZGroup);
		l.zGroupOf[a_index] = group->second;
		l.classOf.resize(std::max<std::size_t>(l.classOf.size(), std::size_t(a_index) + 1), kNoSetClass);
		// A deferred key draws only its range pipelines, which plain draws bind by handle, so it joins no state class.
		if (a_built.deferredOnly) {
			l.classOf[a_index] = kNoSetClass;
			return;
		}
		AdmitToClass(a_built, a_index);
	}

	void DrawPipelines::Impl::ReindexMainSet()
	{
		auto& l = lane;
		l.zGroupOf.assign(l.setPipelines.size(), kNoZGroup);
		l.zGroupFirst.clear();
		l.zGroupMembers.clear();
		l.zGroupKeys.clear();
		l.freeZGroups.clear();
		l.zGroups.clear();
		l.classOf.assign(l.setPipelines.size(), kNoSetClass);
		l.classMembers.clear();
		l.classFree.clear();
		l.classIndex.clear();
		l.stateClasses.store(0, std::memory_order_relaxed);
		l.largestClass.store(0, std::memory_order_relaxed);
		l.counters.zPipelines.store(0, std::memory_order_relaxed);
		l.counters.zDepthOnly.store(0, std::memory_order_relaxed);
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(l.setPipelines.size()); ++i)
			if (l.setPipelines[i])
				IndexMainBuilt(i, *static_cast<const Built*>(l.setPipelines[i].get()));
		++l.setSerial;
	}

	void DrawPipelines::Impl::AdmitToClass(const Built& a_built, std::uint32_t a_index)
	{
		auto& l = lane;
		const auto [found, added] = l.classIndex.try_emplace(a_built.stateClass, static_cast<std::uint32_t>(l.classMembers.size()));
		const std::uint32_t c = found->second;
		if (added) {
			l.classMembers.emplace_back();
			l.classFree.emplace_back();
		}
		auto& members = l.classMembers[c];
		auto& free = l.classFree[c];
		std::uint32_t position;
		if (!free.empty()) {
			position = free.back();
			free.pop_back();
			members[position] = a_index;
		} else {
			position = static_cast<std::uint32_t>(members.size());
			members.push_back(a_index);
		}
		l.classOf[a_index] = (c << kSetClassShift) | position;
		l.stateClasses.store(static_cast<std::uint32_t>(l.classMembers.size()), std::memory_order_relaxed);
		l.largestClass.store(std::max(l.largestClass.load(std::memory_order_relaxed), static_cast<std::uint32_t>(members.size())), std::memory_order_relaxed);
	}

	bool DrawPipelines::Impl::ApplyClasses(SetVersion& a_version)
	{
		auto& l = lane;
		// Each state class gets its own sets and signatures, since a set's pipelines may differ only in their shaders.
		// Without device-generated commands the classes only count positions.
		a_version.classes.resize(l.classMembers.size());
		for (std::size_t c = 0; c < l.classMembers.size(); ++c) {
			const auto& members = l.classMembers[c];
			auto& sets = a_version.classes[c];
			const auto live = std::ranges::find_if(members, [](std::uint32_t a_member) { return a_member != kFreeMember; });
			// Every member left. No draw names the class, so its sets go with this version.
			if (live == members.end()) {
				sets = {};
				continue;
			}
			const auto count = static_cast<std::uint32_t>(members.size());
			// A free position draws nothing. It holds a live member, so the set never names a destroyed pipeline.
			const auto memberAt = [&](std::uint32_t a_position) { return members[a_position] != kFreeMember ? members[a_position] : *live; };
			for (std::uint32_t variant = 0; deviceGenerated && variant < kVariantCount; ++variant) {
				const auto handleOf = [&](std::uint32_t a_position) {
					return static_cast<const Built*>(l.setPipelines[memberAt(a_position)].get())->pipelines[variant]->GetHandle();
				};
				const auto name = fmt::format("DCLF indirect pipelines class {}{}", c, variant == kDepthVariant ? " (depth)" : "");
				// Most classes hold few pipelines, so sets are sized to fit. Nothing else references this version, so an outgrown set is just remade.
				if (sets.sets[variant] && count > sets.capacity[variant]) {
					sets.signatures[variant] = {};
					sets.sets[variant] = {};
				}
				if (!sets.sets[variant]) {
					sets.capacity[variant] = std::min(std::bit_ceil(std::max(count, kFirstClassSetPipelines)), kMaxPipelines);
					sets.initial[variant] = l.setPipelines[memberAt(0)];
				}
				if (!ApplyToSet(sets.sets[variant], sets.written[variant], count, sets.capacity[variant], name.c_str(), handleOf, [&] { return CreateSignature(sets, variant); }))
					return false;
			}
			sets.applied = count;
		}
		a_version.classOf = l.classOf;
		a_version.classOf.resize(l.setPipelines.size(), kNoSetClass);
		return true;
	}

	template <class Check>
	void DrawPipelines::Impl::CheckClassMembers(const SetVersion& a_version, std::uint32_t a_class, const std::vector<std::uint32_t>& a_members,
		std::vector<std::uint8_t>& a_seen, Check&& a_check)
	{
		const auto& sets = a_version.classes[a_class];
		const auto pipelines = static_cast<std::uint32_t>(a_version.pipelines.size());
		auto builtOf = [&](std::uint32_t a_index) {
			return a_index < pipelines ? static_cast<const Built*>(a_version.pipelines[a_index].get()) : nullptr;
		};
		// Every position is checked against the set's initial pipeline, which free positions also hold.
		const Built* initial = static_cast<const Built*>(sets.initial[0].get());
		for (std::uint32_t i = 0; i < sets.applied && i < a_members.size(); ++i) {
			const std::uint32_t member = a_members[i];
			if (member == kFreeMember)
				continue;
			const Built* built = builtOf(member);
			a_check(built != nullptr, [&] { return fmt::format("class {} index {}: member {} is not among the version's {} pipelines", a_class, i, member, pipelines); });
			if (!built)
				continue;
			++a_seen[member];
			const std::uint32_t word = (a_class << kSetClassShift) | i;
			const std::uint32_t stored = member < a_version.classOf.size() ? a_version.classOf[member] : kNoSetClass;
			a_check(stored == word, [&] {
				return fmt::format("pipeline {} at class {} index {}: class word {:#x}, expected {:#x}", member, a_class, i, stored, word);
			});
			// The bug this guards against: a pipeline in a set whose initial pipeline has different fixed-function state.
			if (initial && initial != built) {
				KeyDifference fields;
				a_check(SameState(built->stateClass, initial->stateClass, &fields), [&] {
					return fmt::format("pipeline {} (class {} index {}) differs from the class's initial pipeline: {}", member, a_class, i, fields.fields);
				});
			}
			for (std::uint32_t v = 0; v < kVariantCount; ++v) {
				if (i >= sets.written[v].size() || !built->pipelines[v])
					continue;
				const auto expected = built->pipelines[v]->GetHandle();
				const auto& written = sets.written[v][i];
				a_check(written.index == expected.index && written.generation == expected.generation, [&] {
					return fmt::format("class {} variant {} index {}: handle {}/{} written, pipeline {}'s is {}/{}", a_class, v, i, written.index, written.generation,
						member, expected.index, expected.generation);
				});
			}
		}
	}

	void DrawPipelines::Impl::CheckClasses(const SetVersion& a_version)
	{
		auto& l = lane;
		auto& parity = l.classParity;
		const auto pipelines = static_cast<std::uint32_t>(a_version.pipelines.size());
		std::uint32_t logged = 0;
		auto check = [&](bool a_equal, auto&& a_describe) {
			if (a_equal) {
				parity.Check(true);
				return;
			}
			const std::string text = a_describe();
			parity.Check(false, [&] { return text; });
			if (logged++ < kMaxLoggedFailures)
				logger::warn("[DCLF] set class parity (version of {} indices, {} classes): {} <- SET CLASS", pipelines, a_version.classes.size(), text);
		};
		check(a_version.classOf.size() == pipelines && a_version.classes.size() <= l.classMembers.size(),
			[&] { return fmt::format("the version holds {} class words for {} indices, {} classes of the lane's {}", a_version.classOf.size(), pipelines,
					  a_version.classes.size(), l.classMembers.size()); });
		std::vector<std::uint8_t> seen(pipelines, 0);
		// Deferred keys and free indices are in no class.
		std::vector<std::uint8_t> classless(pipelines, 0);
		std::uint64_t expected = 0;
		for (std::uint32_t g = 0; g < pipelines; ++g) {
			const auto* built = static_cast<const Built*>(a_version.pipelines[g].get());
			classless[g] = !built || built->deferredOnly ? 1 : 0;
			expected += classless[g] ? 0u : 1u;
		}
		std::uint64_t members = 0;
		ankerl::unordered_dense::map<StateClassKey, std::uint32_t, StateClassHash, StateClassEqual> initials;
		for (std::uint32_t c = 0; c < a_version.classes.size() && c < l.classMembers.size(); ++c) {
			const auto& sets = a_version.classes[c];
			const auto& classMembers = l.classMembers[c];
			const auto live = static_cast<std::uint32_t>(std::ranges::count_if(classMembers, [](std::uint32_t a_member) { return a_member != kFreeMember; }));
			members += live;
			if (!live) {
				check(sets.applied == 0 && !sets.sets[0] && !sets.sets[1], [&] { return fmt::format("class {} has no members and still has sets", c); });
				continue;
			}
			check(sets.applied == classMembers.size(), [&] {
				return fmt::format("class {} applies {} positions of its {}", c, sets.applied, classMembers.size());
			});
			for (std::uint32_t v = 0; v < kVariantCount; ++v)
				check(sets.written[v].size() == sets.applied && sets.sets[v] && sets.signatures[v] && sets.initial[v], [&] {
					return fmt::format("class {} variant {}: {} handles written for {} applied, set {}, signature {}, initial {}", c, v, sets.written[v].size(), sets.applied,
						sets.sets[v] ? "made" : "missing", sets.signatures[v] ? "made" : "missing", sets.initial[v] ? "held" : "missing");
				});
			if (const auto* initial = static_cast<const Built*>(sets.initial[0].get())) {
				const auto inserted = initials.try_emplace(initial->stateClass, c);
				check(inserted.second, [&] { return fmt::format("classes {} and {} have equal state", inserted.first->second, c); });
			}
			CheckClassMembers(a_version, c, classMembers, seen, check);
		}
		check(members == expected, [&] { return fmt::format("the classes hold {} pipelines in all, the version {}", members, expected); });
		for (std::uint32_t g = 0; g < pipelines; ++g)
			check(seen[g] == (classless[g] ? 0 : 1), [&] {
				return fmt::format("pipeline {} is in {} classes (class word {:#x})", g, seen[g], g < a_version.classOf.size() ? a_version.classOf[g] : kNoSetClass);
			});
		l.classParityChecks.store(parity.checks, std::memory_order_relaxed);
		l.classParityMismatches.store(parity.mismatches, std::memory_order_relaxed);
	}

	void DrawPipelines::Impl::BuildPulledColour(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, std::span<const std::byte> a_vertex,
		std::span<const std::byte> a_pixel, const PipelineDesc& a_colour, std::string_view a_name, Built& a_built, rhi::PipelinePtr Built::* a_into)
	{
		static std::atomic<std::uint32_t> loggedFailures{ 0 };
		try {
			auto [vertex, pixel] = Parse<2>({ a_vertex, a_pixel });
			CheckPulledBindings(vertex, false);
			CheckPulledBindings(pixel, true);
			PipelineDesc plain(a_zLayout, a_vertex, a_pixel, DXGI_FORMAT_UNKNOWN);
			plain.depthFormat = a_colour.depthFormat;
			plain.raster = a_colour.raster;
			plain.depth = a_colour.depth;
			plain.blend = a_colour.blend;
			plain.targets = a_colour.targets;
			plain.Create(a_device, a_built.*a_into, fmt::format("{} pulled {}", a_name, a_into == &Built::pulledColour ? "color" : "depth"));
		} catch (const std::exception& e) {
			// Without device-generated commands plain draws are the only colour path, so the key fails and stays native.
			if (!DrawPipelines::Get().impl->deviceGenerated)
				throw std::runtime_error(fmt::format("no plain colour pipeline, and no device-generated commands to draw it: {}", e.what()));
			a_built.*a_into = {};
			if (loggedFailures.fetch_add(1) < 8)
				logger::warn("[DCLF] {}: no plain colour pipeline (its forward draws stay device-generated): {}", a_name, e.what());
		}
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildForwardOrDecal(const ProgramFamilySlot& a_slot, std::string_view a_keyName, rhi::Device a_device,
		rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key, const ShaderPrograms::Program* a_program, TargetFormats a_targets,
		EngineState a_state, bool a_frontCCW)
	{
		// A DeferredRanges key is built by BuildDeferred (TryRequestDeferred), never here.
		if (Extensions::FamilyRules(a_key.rasterFlags).deferredRanges)
			throw std::runtime_error(fmt::format("{} key: a deferred range key reached the forward and decal build", a_keyName));
		auto [vertex, pixel] = Parse<2>({ a_program->vertex, a_program->pixel });
		const std::uint32_t decalGroup = RasterDecalGroup(a_key.rasterFlags);
		if (!a_state.valid || (!RasterForward(a_key.rasterFlags) && decalGroup != 1 && decalGroup != 2))
			throw std::runtime_error(fmt::format("an {} key without the forward or a decal group's state", a_keyName));
		CheckBindings(vertex, false);
		CheckBindings(pixel, true);
		CheckVertexAttributes(a_program->vertexAttributes, a_key.vertexLayout);
		auto built = std::make_shared<Built>();
		for (const auto variant : { kColorVariant, kDepthVariant }) {
			AddUsage(vertex, false, built->usage[variant]);
			AddUsage(pixel, true, built->usage[variant]);
		}
		built->tables = std::make_shared<const ConstantTables>(ConstantTables{ ConstantTableOf({ &vertex }, false, a_key), ConstantTableOf({ &pixel }, true, a_key) });
		built->zKey.vertex = ModuleHash(a_program->vertex) ^ a_slot.zSalt;  // never shared with a Lighting pipeline
		built->zKey.vertexBytes = static_cast<std::uint32_t>(a_program->vertex.size());
		built->zKey.pixel = ModuleHash(a_program->pixel);
		built->zKey.pixelBytes = static_cast<std::uint32_t>(a_program->pixel.size());
		const bool test = (a_key.rasterFlags & kRasterForwardDepthTest) != 0, write = (a_key.rasterFlags & kRasterForwardDepthWrite) != 0;
		for (std::uint32_t variant = 0; variant < kVariantCount; ++variant) {
			const bool depthOnly = variant == kDepthVariant;
			PipelineDesc desc(a_layout, a_program->vertex, a_program->pixel, a_targets.depth);
			desc.flags.flags = DrawPipelines::Get().IndirectBindable() ? rhi::PipelineFlags_IndirectBindable : rhi::PipelineFlags_None;
			desc.raster.rs.cull = (a_key.rasterFlags & kRasterTwoSided) ? rhi::CullMode::None : rhi::CullMode::Back;
			desc.raster.rs.frontCCW = a_frontCCW;
			auto& depth = desc.depth.ds;
			depth.depthWrite = !depthOnly && write;
			depth.depthEnable = depthOnly || test || write;
			depth.depthFunc = (depthOnly || test) ? rhi::CompareOp::LessEqual : rhi::CompareOp::Always;
			// Decals use LESS_EQUAL and only the opaque group's depth variant writes depth. Decals draw with the engine's bias.
			if (a_key.rasterFlags & kRasterDecalNudge) {
				desc.raster.rs.depthBias = a_state.depthBias;
				desc.raster.rs.depthBiasClamp = a_state.depthBiasClamp;
				desc.raster.rs.slopeScaledDepthBias = a_state.slopeScaledDepthBias;
			}
			if (decalGroup) {
				depth.depthEnable = true;
				depth.depthWrite = depthOnly && decalGroup == 1;
				depth.depthFunc = rhi::CompareOp::LessEqual;
			}
			if (!depthOnly) {
				desc.blend.bs = a_state.blend;
				desc.Colours(a_targets);
				for (std::uint32_t i = decalGroup ? 0u : 1u; i < a_targets.colorCount && i < 8; ++i) {
					if (decalGroup && ((pixel.outputLocations >> i) & 1))
						continue;
					desc.blend.bs.attachments[i].enable = false;
					desc.blend.bs.attachments[i].writeMask = static_cast<rhi::ColorWriteEnable>(0);
				}
			}
			built->stateClass.variants[variant] = desc.State(pixel);
			// D3D12 builds only the pulled pipelines.
			if (!DrawPipelines::Get().impl->d3d12)
				desc.Create(a_device, built->pipelines[variant], fmt::format("{} {}", a_keyName, depthOnly ? "depth" : "color"));
			if (!depthOnly)
				BuildPulledColour(a_device, a_zLayout, a_program->pulledVertex, a_program->pulledPixel, desc, a_keyName, *built);
			else if (decalGroup == 1)
				BuildPulledColour(a_device, a_zLayout, a_program->pulledVertex, a_program->pulledPixel, desc, a_keyName, *built, &Built::pulledDecalDepth);
		}
		return built;
	}

	org::services::PipelinePayload DrawPipelines::Impl::Build(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key,
		const ShaderPrograms::Program* a_program, TargetFormats a_targets, EngineState a_state, bool a_frontCCW)
	{
		if (const auto family = KeyFamily(a_key.rasterFlags); family != Api::ProgramFamily::Count)
			return BuildForwardOrDecal(ProgramFamilySlotOf(family), Extensions::ProgramFamilyOf(family).keyName, a_device, a_layout, a_zLayout, a_key, a_program, a_targets, a_state,
				a_frontCCW);
		DCLF_ZONE("CS.DCLF.Pipelines.BuildMain");
		auto [vertex, pixel, depthPixel, pulledVertex, pulledDepthPixel] = [&] {
			DCLF_ZONE("CS.DCLF.Pipelines.BuildMain.Parse");
			return Parse<5>({ a_program->vertex, a_program->pixel, a_program->depthPixel, a_program->pulledVertex, a_program->pulledDepthPixel });
		}();
		{
			DCLF_ZONE("CS.DCLF.Pipelines.BuildMain.Check");
			CheckBindings(vertex, false);
			CheckBindings(pixel, true);
			CheckBindings(depthPixel, true);
			CheckPulledBindings(pulledVertex, false);
			CheckPulledBindings(pulledDepthPixel, true);
		}
		// Both vertex stages read the same attributes.
		CheckVertexAttributes(a_program->vertexAttributes, a_key.vertexLayout);
		auto built = std::make_shared<Built>();
		const bool pulledPixel = FragmentDefersDepth(a_program->pulledDepthPixel);
		AddUsage(vertex, false, built->usage[kColorVariant]);
		AddUsage(pixel, true, built->usage[kColorVariant]);
		AddUsage(vertex, false, built->usage[kDepthVariant]);
		AddUsage(depthPixel, true, built->usage[kDepthVariant]);
		built->tables = std::make_shared<const ConstantTables>(ConstantTables{ ConstantTableOf({ &vertex }, false, a_key), ConstantTableOf({ &pixel, &depthPixel }, true, a_key) });
		// Decal groups: an opaque-group decal writes depth in the decal depth pass, a blended decal writes none, and a multi-index
		// layer writes depth from its colour draw after its host is shaded.
		const std::uint32_t decalGroup = a_state.valid ? RasterDecalGroup(a_key.rasterFlags) : 0u;
		// A terrain key has the engine's blend but no decal depth. Its colour variant tests as Terrain Blending's replay does:
		// group 1 LESS_EQUAL with writes, group 2 EQUAL.
		const std::uint32_t terrainGroup = RasterTerrainGroup(a_key.rasterFlags);
		const bool engineDepth = a_state.valid && terrainGroup == 0;
		// A forward key draws after the deferred composite on the colour pass's eight attachments, writing only the main target.
		// Its depth variant is never drawn.
		const bool forward = a_state.valid && RasterForward(a_key.rasterFlags);
		for (std::uint32_t variant = 0; variant < kVariantCount; ++variant) {
			const bool depthOnly = variant == kDepthVariant;
			PipelineDesc desc(a_layout, a_program->vertex, depthOnly ? a_program->depthPixel : a_program->pixel, a_targets.depth);
			desc.flags.flags = DrawPipelines::Get().IndirectBindable() ? rhi::PipelineFlags_IndirectBindable : rhi::PipelineFlags_None;
			auto& raster = desc.raster.rs;
			raster.cull = (a_key.rasterFlags & kRasterTwoSided) ? rhi::CullMode::None : rhi::CullMode::Back;
			// An execution set's pipelines must share depth bias, so a biased decal gets its own state class.
			if (a_key.rasterFlags & kRasterDecalNudge) {
				raster.depthBias = a_state.depthBias;
				raster.depthBiasClamp = a_state.depthBiasClamp;
				raster.slopeScaledDepthBias = a_state.slopeScaledDepthBias;
			}
			raster.frontCCW = a_frontCCW;
			auto& depth = desc.depth.ds;
			depth.depthEnable = true;
			// Colour tests EQUAL against DCLF's Z-prepass. LESS_EQUAL would light foliage fragments the prepass's alpha test discarded.
			// Decals keep LESS_EQUAL because their bias never passes EQUAL.
			depth.depthWrite = depthOnly ? decalGroup != 2 : (decalGroup == 3 || terrainGroup == 1);
			depth.depthFunc = depthOnly ? (engineDepth ? rhi::CompareOp::LessEqual : rhi::CompareOp::Less) :
			                              ((engineDepth || terrainGroup == 1) ? rhi::CompareOp::LessEqual : rhi::CompareOp::Equal);
			if (forward) {
				const bool test = (a_key.rasterFlags & kRasterForwardDepthTest) != 0, write = (a_key.rasterFlags & kRasterForwardDepthWrite) != 0;
				depth.depthWrite = !depthOnly && write;
				depth.depthEnable = depthOnly || test || write;
				depth.depthFunc = (depthOnly || test) ? rhi::CompareOp::LessEqual : rhi::CompareOp::Always;
			}
			if (!depthOnly) {
				// Keys with engine state blend exactly as the engine says. Others do not blend.
				if (a_state.valid || a_state.blendOnly)
					desc.blend.bs = a_state.blend;
				desc.Colours(a_targets);
				if (forward)
					for (std::uint32_t i = 1; i < a_targets.colorCount && i < 8; ++i) {
						desc.blend.bs.attachments[i].enable = false;
						desc.blend.bs.attachments[i].writeMask = static_cast<rhi::ColorWriteEnable>(0);
					}
			}
			built->stateClass.variants[variant] = desc.State(depthOnly ? depthPixel : pixel);
			const std::string keyName = fmt::format("vs {:08X} ps {:08X} flags {:08X} runtime {:08X} {:08X}", a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.rasterFlags,
				a_key.runtimeVertex, a_key.runtimePixel);
			// On D3D12 no layout maps the unpulled stages' registers, so only the pulled pipelines are made.
			if (!DrawPipelines::Get().impl->d3d12)
				desc.Create(a_device, built->pipelines[variant], fmt::format("{} {}", keyName, depthOnly ? "depth" : "color"));
			if (!depthOnly) {
				BuildPulledColour(a_device, a_zLayout, a_program->pulledVertex, a_program->pulledPixel, desc,
					fmt::format("{} {}", forward ? "Lighting forward" : terrainGroup ? "Lighting terrain" : RasterDecalGroup(a_key.rasterFlags) ? "Lighting decal" : "Lighting main", keyName), *built);
				continue;
			}
			// The Z-prepass plain-draw pipeline. Without a pixel stage it uses the depth-only vertex build. An alpha-tested one uses the
			// full stage's build that passes its pixel stage the texture indices (ShaderStageSpec::depthTex).
			const auto& zVertex = pulledPixel ? a_program->pulledDepthTexVertex : (!a_program->pulledDepthVertex.empty() ? a_program->pulledDepthVertex : a_program->pulledVertex);
			if (&zVertex != &a_program->pulledVertex)
				CheckPulledBindings(Parse<1>({ zVertex })[0], false);
			auto& zKey = built->zKey;
			zKey.vertex = ModuleHash(zVertex);
			zKey.vertexBytes = static_cast<std::uint32_t>(zVertex.size());
			zKey.pixel = pulledPixel ? ModuleHash(a_program->pulledDepthPixel) : 0;
			zKey.pixelBytes = pulledPixel ? static_cast<std::uint32_t>(a_program->pulledDepthPixel.size()) : 0;
			zKey.cull = static_cast<std::uint32_t>(raster.cull);
			zKey.depthWrite = depth.depthWrite ? 1u : 0u;
			zKey.depthFunc = static_cast<std::uint32_t>(depth.depthFunc);
			zKey.depthBias = std::bit_cast<std::uint32_t>(static_cast<float>(raster.depthBias));
			zKey.depthBiasClamp = std::bit_cast<std::uint32_t>(raster.depthBiasClamp);
			zKey.slopeScaledDepthBias = std::bit_cast<std::uint32_t>(raster.slopeScaledDepthBias);
			zKey.terrainNear = terrainGroup == 1 ? 1u : 0u;
			PipelineDesc pulled(a_zLayout, zVertex, pulledPixel ? std::span<const std::byte>(a_program->pulledDepthPixel) : std::span<const std::byte>{}, a_targets.depth);
			pulled.raster = desc.raster;
			pulled.depth = desc.depth;
			pulled.blend = desc.blend;
			pulled.targets = desc.targets;
			pulled.Create(a_device, built->pulledDepth, fmt::format("{} pulled depth", keyName));
			built->pulledDepthStage = zVertex;
			built->pulledDepthRaster = pulled.raster;
			built->depthFormat = a_targets.depth;
			// The focus marks redraw a focus target's members over the main depth and set the stencil to target index + 1, as
			// Main::RenderDepth does for the shadow mask's focus test. A small bias toward the camera keeps every pixel of the
			// member's own depth passing when another vertex build of it wrote that depth.
			PipelineDesc mark = pulled;
			mark.depth.ds.depthEnable = true;
			mark.depth.ds.depthWrite = false;
			mark.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
			mark.depth.ds.stencilEnable = true;
			mark.depth.ds.stencilReadMask = 0xFF;
			mark.depth.ds.stencilWriteMask = 0xFF;
			mark.depth.ds.front = { rhi::StencilOp::Keep, rhi::StencilOp::Keep, rhi::StencilOp::Replace, rhi::CompareOp::Always };
			mark.depth.ds.back = mark.depth.ds.front;
			mark.raster.rs.depthBias -= kFocusMarkDepthBias;
			mark.Create(a_device, built->pulledMark, fmt::format("{} pulled focus mark", keyName));
		}
		return built;
	}

	std::uint64_t DrawPipelines::Impl::PackDeferredState(const Api::DeferredRangeState& a_state)
	{
		const std::array<std::uint8_t, 8> bytes{ a_state.blendMode, a_state.alphaToCoverage, a_state.writeMode, a_state.blendExtra, a_state.depthMode,
			a_state.stencilMode, a_state.stencilWriteMask, static_cast<std::uint8_t>(a_state.twoSided ? 1 : 0) };
		return std::bit_cast<std::uint64_t>(bytes);
	}

	Api::DeferredRangeState DrawPipelines::Impl::UnpackDeferredState(std::uint64_t a_packed)
	{
		const auto bytes = std::bit_cast<std::array<std::uint8_t, 8>>(a_packed);
		return { .blendMode = bytes[0], .alphaToCoverage = bytes[1], .writeMode = bytes[2], .blendExtra = bytes[3], .depthMode = bytes[4], .stencilMode = bytes[5],
			.stencilWriteMask = bytes[6], .twoSided = bytes[7] != 0 };
	}

	void DrawPipelines::Impl::TryRequestDeferred(const PipelineKey& a_key, std::uint32_t a_slot)
	{
		auto& l = lane;
		const auto* input = l.input.get();  // TryRequest checked it
		const auto family = KeyFamily(a_key.rasterFlags);
		const auto f = static_cast<std::size_t>(family);
		const auto& familyEntry = Extensions::ProgramFamilyOf(family);
		const auto* shader = static_cast<const RE::BSShader*>(input->familySource[f]);
		// The manifest lists the key and the winding; the build reads the session's range states and targets.
		const auto manifestTag = DeferredManifestTag(a_key);
		auto manifestIdentity = DeferredManifestIdentity(a_key, *input->frontCCW);
		ProgramFailure programFailed;
		auto fail = [&](std::string_view a_why) {
			if (StartupOnly(a_key))
				return ForgetStartupKey(a_key, a_why);
			RequireCompiled(programFailed);
			// Its objects are left out until a shader reload makes its programs again.
			PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
			l.FailForGood(a_key);
			l.dirty = true;
			l.programFamilyCounters[f].failed.fetch_add(1, std::memory_order_relaxed);
			if (l.loggedFailures++ < kMaxLoggedFailures)
				logger::warn("[DCLF] {} pipeline {}: its objects {}: {}", familyEntry.name, DescribeKey(a_key), LeftOutPhrase(true), a_why);
			NoteDropped("pipelines", "a program family's pipeline cannot be built", fmt::format("{} pipeline {}", familyEntry.name, DescribeKey(a_key)));
		};
		const auto own = ShaderPrograms::Get().FindFamily(family, a_key, *shader, &programFailed);
		if (programFailed.failed)
			return fail(ProgramFailureReason(programFailed));
		if (!own) {
			l.programWaiters[ShaderPrograms::Get().FamilyProgramId(family, a_key)].push_back(a_key);
			return;
		}
		const auto draws = Extensions::DeferredDrawsOf(a_key);
		if (!draws.ranges)
			return fail("no deferred range draws it");
		const Api::DeferredKey key{ a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.rasterFlags, a_key.passDescriptor, a_key.vertexLayout };
		std::array<DeferredRangeBuild, Api::kDeferredRanges> ranges{};
		for (std::uint32_t r = 0; r < Api::kDeferredRanges; ++r) {
			if (!((draws.ranges >> r) & 1u))
				continue;
			const auto& entry = Extensions::DeferredRanges()[r];
			auto& range = ranges[r];
			range.drawn = true;
			// Another technique's program, such as the water mask's Stencil technique for a surface key, or the surface's technique in the
			// frames with the camera under water. Null for the key's own. False when the key fails or waits for it.
			const auto programOf = [&](Api::DeferredKey (*a_programKey)(const Api::DeferredKey&), std::shared_ptr<const ShaderPrograms::Program>& a_out) {
				if (!a_programKey)
					return true;
				const auto programKey = a_programKey(key);
				PipelineKey other = a_key;
				other.vertexDescriptor = programKey.vertexDescriptor;
				other.pixelDescriptor = programKey.pixelDescriptor;
				if (other.vertexDescriptor == a_key.vertexDescriptor && other.pixelDescriptor == a_key.pixelDescriptor)
					return true;
				a_out = ShaderPrograms::Get().FindFamily(family, other, *shader, &programFailed);
				if (programFailed.failed) {
					fail(fmt::format("range {}'s program (VS {:08X} PS {:08X}) failed", entry.name, other.vertexDescriptor, other.pixelDescriptor));
					return false;
				}
				if (!a_out) {
					l.programWaiters[ShaderPrograms::Get().FamilyProgramId(family, other)].push_back(a_key);
					return false;
				}
				return true;
			};
			if (!programOf(entry.contribution.programKey, range.program) || !programOf(entry.contribution.alternateKey, range.alternate))
				return;
			Api::DeferredRangeState wanted{};
			if (!entry.contribution.state(key, wanted))
				return fail(fmt::format("range {} has no state for it", entry.name));
			range.twoSided = wanted.twoSided;
			// The render thread reads the engine's state objects once, at its next capture, and the key waits for them.
			const auto packed = PackDeferredState(wanted);
			const auto* states = input->deferredStates.get();
			const DeferredEngineState* state = nullptr;
			if (states)
				if (const auto found = states->find(packed); found != states->end())
					state = &found->second;
			if (!state) {
				if (l.deferredStatesAsked.insert(packed).second)
					completions->deferredStateRequests.Push(packed);
				l.blocked.push_back(a_key);
				return;
			}
			if (!state->valid)
				return fail(fmt::format("the engine's state for range {} (blend [{}][{}][{}][{}], depth {}, stencil {}) cannot be built", entry.name, wanted.blendMode,
					wanted.alphaToCoverage, wanted.writeMode, wanted.blendExtra, wanted.depthMode, wanted.stencilMode));
			range.state = *state;
			range.targets = input->deferredTargets[r];
			if (!range.targets.read) {
				l.blocked.push_back(a_key);
				return;
			}
		}
		if (l.Full()) {
			l.blocked.push_back(a_key);
			return;
		}
		const std::string_view keyName = familyEntry.keyName;
		const std::string id = fmt::format("dclf.{}.{:08X}.{:08X}.{:08X}.{:X}.{:016X}", keyName, a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.passDescriptor,
			a_key.rasterFlags, a_key.vertexLayout);
		// A hot reload rebuilds the key's own program. Another range's program stays the one captured here until the sources move.
		const auto build = [device = device, zLayout = zLayout->GetHandle(), key = a_key, ranges, depth = input->targets.depth, frontCCW = *input->frontCCW, family,
							   keyName](const ShaderPrograms::Program& a_program) {
			return BuildDeferred(ProgramFamilySlotOf(family), keyName, device, zLayout, key, a_program, ranges, depth, frontCCW);
		};
		auto live = MakeLive(id, ShaderPrograms::SourcePathOf(*shader), *own, [family, key = a_key, shader](ShaderPrograms::Rebuilt<ShaderPrograms::Program> a_done) {
			ShaderPrograms::Get().RebuildFamily(family, key, *shader, std::move(a_done));
		}, build);
		l.entries.try_emplace(a_key);
		RequestBuild([build, own] { return build(*own); },
			[completions = completions, key = a_key, generation = l.generation, live = std::move(live), manifestTag, manifestIdentity = std::move(manifestIdentity)](
				Artifact a_artifact) {
				// A built key is listed for the next startup's pipeline step, and a failed one is dropped.
				if (a_artifact)
					PipelineManifest::Get().Record(manifestTag, manifestIdentity, {});
				else
					PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
				completions->main.Push({ key, generation, a_artifact, live });
				WakePipelineLane();
			});
		l.counters.requested.fetch_add(1, std::memory_order_relaxed);
		l.programFamilyCounters[f].requested.fetch_add(1, std::memory_order_relaxed);
		// A key the manifest listed was requested by the startup step and waited for a world frame's range states.
		if (!precompile.listedDeferred.contains(a_key) && !l.warmed.contains(a_key))
			LogOnDemandBuild(a_key, family, a_slot);
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildDeferred(const ProgramFamilySlot& a_slot, std::string_view a_keyName, rhi::Device a_device,
		rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key, const ShaderPrograms::Program& a_program, const std::array<DeferredRangeBuild, Api::kDeferredRanges>& a_ranges,
		DXGI_FORMAT a_depthFormat, bool a_frontCCW)
	{
		auto built = std::make_shared<Built>();
		built->deferredOnly = true;
		// The key's own program names it: its constant tables, and a Z key that no bucket ever takes.
		{
			auto [vertex, pixel] = Parse<2>({ a_program.vertex, a_program.pixel });
			built->tables = std::make_shared<const ConstantTables>(ConstantTables{ ConstantTableOf({ &vertex }, false, a_key), ConstantTableOf({ &pixel }, true, a_key) });
		}
		built->zKey.vertex = ModuleHash(a_program.vertex) ^ a_slot.zSalt;
		built->zKey.vertexBytes = static_cast<std::uint32_t>(a_program.vertex.size());
		built->zKey.pixel = ModuleHash(a_program.pixel);
		built->zKey.pixelBytes = static_cast<std::uint32_t>(a_program.pixel.size());
		built->deferredStencil = Extensions::DeferredDrawsOf(a_key).stencilRef;
		for (std::uint32_t r = 0; r < Api::kDeferredRanges; ++r) {
			const auto& range = a_ranges[r];
			if (!range.drawn)
				continue;
			const auto& name = Extensions::DeferredRanges()[r].name;
			const auto create = [&](const ShaderPrograms::Program& a_from, rhi::PipelinePtr& a_into, std::string_view a_use) {
				auto [vertex, pixel, pulledVertex, pulledPixel] = Parse<4>({ a_from.vertex, a_from.pixel, a_from.pulledVertex, a_from.pulledPixel });
				CheckPulledBindings(pulledVertex, false);
				CheckPulledBindings(pulledPixel, true);
				CheckVertexAttributes(a_from.vertexAttributes, a_key.vertexLayout);
				// The device-generated stages bind the registers the pulled ones read, so the commit resolves them for both.
				for (const auto variant : { kColorVariant, kDepthVariant }) {
					AddUsage(vertex, false, built->usage[variant]);
					AddUsage(pixel, true, built->usage[variant]);
				}
				PipelineDesc desc(a_zLayout, a_from.pulledVertex, a_from.pulledPixel, a_depthFormat);
				desc.raster.rs.cull = range.twoSided ? rhi::CullMode::None : rhi::CullMode::Back;
				desc.raster.rs.frontCCW = a_frontCCW;
				desc.depth.ds = range.state.depthStencil;
				desc.blend.bs = range.state.blend;
				desc.blend.bs.independentBlend = true;
				for (std::uint32_t i = 0; i < range.targets.count; ++i)
					desc.targets.rt.formats[desc.targets.rt.count++] = range.targets.formats[i];
				desc.blend.bs.numAttachments = desc.targets.rt.count;
				// An attachment the pixel stage has no output for keeps its contents, as DXVK builds the engine's pipeline.
				for (std::uint32_t i = 0; i < desc.targets.rt.count; ++i)
					if (!((pulledPixel.outputLocations >> i) & 1u)) {
						desc.blend.bs.attachments[i].enable = false;
						desc.blend.bs.attachments[i].writeMask = static_cast<rhi::ColorWriteEnable>(0);
					}
				desc.Create(a_device, a_into, fmt::format("{} {}{} VS {:08X} PS {:08X} layout {:016X}", a_keyName, name, a_use, a_key.vertexDescriptor,
					a_key.pixelDescriptor, a_key.vertexLayout));
				if (!a_into)
					throw std::runtime_error(fmt::format("{} key: its {}{} pipeline was not created", a_keyName, name, a_use));
			};
			create(range.program ? *range.program : a_program, built->pulledDeferred[r], "");
			if (range.alternate)
				create(*range.alternate, built->pulledDeferredAlternate[r], " alternate");
		}
		return built;
	}

	bool DrawPipelines::Impl::CreateSignature(SetVersion::ClassSets& a_class, std::uint32_t a_variant)
	{
		// No vertex buffer arguments, since the vertex stages pull their attributes
		// (VUID-VkGeneratedCommandsInfoEXT-indirectCommandsLayout-11079).
		rhi::IndirectArg args[4]{};
		args[0].kind = rhi::IndirectArgKind::PipelineIndex;
		args[1].kind = rhi::IndirectArgKind::Constant;
		// DrawSequence bytes 4-99 go to the push data.
		args[1].u.rootConstants = { 0, 0, kDrawPushArgumentWords };
		args[2].kind = rhi::IndirectArgKind::IndexBuffer;
		args[3].kind = rhi::IndirectArgKind::DrawIndexed;
		rhi::CommandSignatureDesc desc{};
		desc.args = { args, 4 };
		desc.byteStride = sizeof(DrawSequence);
		// One per state class and variant, so a call selects only from its class's set.
		desc.pipelineSet = a_class.sets[a_variant]->GetHandle();
		desc.explicitPreprocess = true;
		return device.CreateCommandSignature(desc, layout->GetHandle(), a_class.signatures[a_variant]) == rhi::Result::Ok;
	}

	IndirectState GetIndirectState(const PipelineCatalog& a_catalog)
	{
		const auto& pipelines = DrawPipelines::Get();
		const auto& impl = *pipelines.impl;
		IndirectState state;
		if (!IndirectStateValid(a_catalog))
			return state;
		auto version = std::static_pointer_cast<const DrawPipelines::Impl::SetVersion>(a_catalog.setVersion);
		state.classes.resize(version->classes.size());
		for (std::size_t c = 0; c < version->classes.size(); ++c) {
			const auto& sets = version->classes[c];
			for (std::uint32_t variant = 0; variant < kVariantCount; ++variant) {
				if (sets.sets[variant])
					state.classes[c].sets[variant] = sets.sets[variant]->GetHandle();
				if (sets.signatures[variant])
					state.classes[c].signatures[variant] = sets.signatures[variant]->GetHandle();
			}
			state.classes[c].pipelines = sets.applied;
		}
		state.classOf = version->classOf;
		state.zGroups = version->zGroupOf;
		state.zPipelines.reserve(version->zGroupFirst.size());
		state.zAlphaTested.reserve(version->zGroupFirst.size());
		for (const auto first : version->zGroupFirst) {
			// A free group names no pipeline, and no index names it.
			const auto* built = first < version->pipelines.size() ? static_cast<const DrawPipelines::Impl::Built*>(version->pipelines[first].get()) : nullptr;
			if (!built) {
				state.zPipelines.emplace_back();
				state.zAlphaTested.push_back(0);
				state.zMarkPipelines.emplace_back();
				continue;
			}
			// Effect pipelines have no Z-prepass pipeline.
			const auto& pulledDepth = built->pulledDepth;
			state.zPipelines.push_back(pulledDepth ? pulledDepth->GetHandle() : decltype(pulledDepth->GetHandle()){});
			state.zAlphaTested.push_back(built->zKey.pixel != 0 ? 1 : 0);
			state.zMarkPipelines.push_back(built->pulledMark ? built->pulledMark->GetHandle() : decltype(built->pulledMark->GetHandle()){});
		}
		state.plainColour.reserve(version->pipelines.size());
		state.plainDepth.reserve(version->pipelines.size());
		// Only a deferred family's keys have deferred pipelines, so without one these stay empty and cost nothing.
		bool anyDeferred = false;
		for (const auto& payload : version->pipelines)
			if (payload)
				for (const auto& pipeline : static_cast<const DrawPipelines::Impl::Built*>(payload.get())->pulledDeferred)
					anyDeferred = anyDeferred || pipeline;
		state.colour.reserve(version->pipelines.size());
		state.depth.reserve(version->pipelines.size());
		for (const auto& payload : version->pipelines) {
			// A free index draws nothing: null handles keep the arrays by index.
			if (!payload) {
				state.colour.emplace_back();
				state.depth.emplace_back();
				state.plainColour.emplace_back();
				state.plainDepth.emplace_back();
				if (anyDeferred)
					for (std::size_t r = 0; r < Api::kDeferredRanges; ++r) {
						state.deferred[r].emplace_back();
						state.deferredAlternate[r].emplace_back();
						state.deferredStencil[r].push_back(0);
					}
				continue;
			}
			const auto* built = static_cast<const DrawPipelines::Impl::Built*>(payload.get());
			const auto& colour = built->pipelines[kColorVariant];
			state.colour.push_back(colour ? colour->GetHandle() : decltype(colour->GetHandle()){});
			const auto& depth = built->pipelines[kDepthVariant];
			state.depth.push_back(depth ? depth->GetHandle() : decltype(depth->GetHandle()){});
			const auto& pulledColour = built->pulledColour;
			state.plainColour.push_back(pulledColour ? pulledColour->GetHandle() : decltype(pulledColour->GetHandle()){});
			const auto& pulledDepth = built->pulledDecalDepth ? built->pulledDecalDepth : built->pulledDepth;
			state.plainDepth.push_back(pulledDepth ? pulledDepth->GetHandle() : decltype(pulledDepth->GetHandle()){});
			if (anyDeferred)
				for (std::size_t r = 0; r < Api::kDeferredRanges; ++r) {
					const auto& deferred = built->pulledDeferred[r];
					state.deferred[r].push_back(deferred ? deferred->GetHandle() : decltype(deferred->GetHandle()){});
					const auto& alternate = built->pulledDeferredAlternate[r] ? built->pulledDeferredAlternate[r] : deferred;
					state.deferredAlternate[r].push_back(alternate ? alternate->GetHandle() : decltype(alternate->GetHandle()){});
					state.deferredStencil[r].push_back(built->deferredStencil[r]);
				}
		}
		state.zLayout = impl.zLayout->GetHandle();
		state.zDrawSignature = impl.zDrawSignature->GetHandle();
		if (a_catalog.refraction.pipeline && impl.shadowLayout && impl.shadowDrawSignature) {
			state.refraction = (*static_cast<const rhi::PipelinePtr*>(a_catalog.refraction.pipeline.get()))->GetHandle();
			state.refractionFormat = a_catalog.refraction.format;
			state.refractionLayout = impl.shadowLayout->GetHandle();
			state.refractionDrawSignature = impl.shadowDrawSignature->GetHandle();
		}
		state.version = std::move(version);
		state.layout = impl.layout->GetHandle();
		state.valid = true;
		return state;
	}

	bool IndirectStateValid(const PipelineCatalog& a_catalog)
	{
		return a_catalog.setVersion && DrawPipelines::Get().impl->layout;
	}

	bool ZGroupPipelineReady(const PipelineCatalog& a_catalog, std::uint32_t a_setIndex)
	{
		if (!IndirectStateValid(a_catalog))
			return false;
		const auto& version = *static_cast<const DrawPipelines::Impl::SetVersion*>(a_catalog.setVersion.get());
		if (a_setIndex >= version.zGroupOf.size())
			return false;
		const std::uint32_t group = version.zGroupOf[a_setIndex];
		if (group >= version.zGroupFirst.size() || version.zGroupFirst[group] >= version.pipelines.size())
			return false;
		const auto* built = static_cast<const DrawPipelines::Impl::Built*>(version.pipelines[version.zGroupFirst[group]].get());
		if (!built)
			return false;
		const auto& pulledDepth = built->pulledDepth;
		return pulledDepth && pulledDepth->GetHandle().valid();
	}

	struct PicturePipelineAccess
	{
		using Impl = DrawPipelines::Impl;
		static PicturePipelines Make(const PipelineCatalog& a_catalog, rhi::Device a_device, std::span<const std::byte> a_pixel, DXGI_FORMAT a_target)
		{
			PicturePipelines out;
			if (!IndirectStateValid(a_catalog))
				return out;
			const auto version = std::static_pointer_cast<const Impl::SetVersion>(a_catalog.setVersion);
			out.version = version;
			ankerl::unordered_dense::set<const std::byte*> stages;
			for (const auto first : version->zGroupFirst) {
				if (first >= version->pipelines.size() || !version->pipelines[first])
					continue;
				const auto& built = *static_cast<const Impl::Built*>(version->pipelines[first].get());
				if (!built.pulledDepth)
					continue;
				if (stages.insert(built.pulledDepthStage.data()).second)
					out.stageBytes += built.pulledDepthStage.size();
				try {
					Impl::PipelineDesc desc(DrawPipelines::Get().impl->zLayout->GetHandle(), built.pulledDepthStage, a_pixel, built.depthFormat);
					desc.raster = built.pulledDepthRaster;
					desc.depth.ds.depthEnable = true;
					desc.depth.ds.depthWrite = false;
					desc.depth.ds.depthFunc = rhi::CompareOp::Equal;
					desc.Colour(a_target);
					desc.Create(a_device, out.pipelines.emplace_back(built.pulledDepth->GetHandle(), rhi::PipelinePtr{}).second, "object picture");
				} catch (const std::exception& e) {
					out.pipelines.pop_back();
					if (!out.failed++)
						out.error = e.what();
				}
			}
			return out;
		}
	};

	PicturePipelines MakePicturePipelines(const PipelineCatalog& a_catalog, rhi::Device a_device, std::span<const std::byte> a_pixel, DXGI_FORMAT a_target)
	{
		return PicturePipelineAccess::Make(a_catalog, a_device, a_pixel, a_target);
	}

	bool FrameIndirectStateValid()
	{
		const auto* catalog = FrameCatalog();
		return catalog && IndirectStateValid(*catalog);
	}
}
