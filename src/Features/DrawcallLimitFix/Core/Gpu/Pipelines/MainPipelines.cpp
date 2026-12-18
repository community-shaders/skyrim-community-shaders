// The main set: Z-prepass and colour pipelines for Lighting and program family keys, from request to the indirect state epochs bind.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Gpu/BuildExecutor.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "Features/DrawcallLimitFix/Diagnostics/ReplayCapture/ReplayCapture.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/EngineStates.h"
#include "Features/DrawcallLimitFix/Core/Extensions/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Extensions/DrawFamilies.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Materials.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ProgramFamilies.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Views.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/LatestSlot.h"
#include "Features/DrawcallLimitFix/Core/Scene/SceneWake.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"

#include "RenderGraph/RenderGraphRuntime.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/SpirvReflection.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Shading/EngineShaders.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Lookups.h"
#include "Features/DrawcallLimitFix/Core/Shading/VertexInput.h"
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
#include "Features/DrawcallLimitFix/Diagnostics/Observation.h"
#include "Features/DrawcallLimitFix/Diagnostics/Policy.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "Features/DrawcallLimitFix/Core/Render/Dropped.h"

namespace DCLF
{
	namespace
	{
		// The focus mark pipelines' constant depth bias toward the camera, in the depth format's smallest steps.
		constexpr float kFocusMarkDepthBias = 8.0f;

		/** @brief A pulled Lighting stage's key in the replay capture, as ShaderPrograms names its stage line. */
		std::string ReplayStageKey(const ShaderStageSpec& a_stage)
		{
			return ReplayCapture::StageKey(a_stage.pixel, a_stage.depth, true, false, a_stage.descriptor, a_stage.literals, a_stage.runtimeVertex, a_stage.runtimePixel,
				a_stage.depthTex, a_stage.pixel && !a_stage.depth && a_stage.lateDepth, a_stage.depthAlpha);
		}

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
			return mainRanges;
		}
	}

	void DrawPipelines::RequestLighting(const PipelineKey& a_key, std::uint32_t a_slot)
	{
		impl->completions->requests.Push({ a_key, a_slot });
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
		// The startup pipeline step's keys are not: they build before play.
		const bool startup = precompile.main.contains(a_key);
		std::uint8_t onDemand = 0;
		bool programFailed = false;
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
		if (programFailed) {
			// Its objects stay native until a shader reload makes its program again.
			l.FailForGood(a_key);
			l.dirty = true;
			if (member && !precompile.expandedMain.contains(a_key))
				l.programFamilyCounters[f].failed.fetch_add(1, std::memory_order_relaxed);
			PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
			return;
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
		if (!found || !found->valid)
			return;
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
		// A built key is listed in the pipeline manifest for the next startup, and a failed one is dropped from it. An expanded key
		// is listed only once play asks for it (PromoteExpanded).
		// The startup step's build queues behind play's until play asks for its key.
		std::shared_ptr<BackgroundBuild> background;
		if (startup && !precompile.playAskedMain.contains(a_key))
			precompile.backgroundMain.insert_or_assign(a_key, background = std::make_shared<BackgroundBuild>());
		auto done = [completions = completions, key = a_key, generation = l.generation, live = std::move(live), manifestTag, manifestIdentity = std::move(manifestIdentity),
						manifestInputs = std::move(manifestInputs), expanded = precompile.expandedMain.contains(a_key)](Artifact a_artifact) {
			if (a_artifact && !expanded)
				PipelineManifest::Get().Record(manifestTag, manifestIdentity, manifestInputs);
			else
				PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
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
		if (!startup)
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
			l.dirty = true;
			if (!artifact) {
				entry.failed = true;
				++l.failedEntries;
				// An expanded key may well not build. The startup step lists it as unbuildable and counts it in its summary.
				if (precompile.expandedMain.contains(key))
					return;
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
			const auto* built = static_cast<const Built*>(artifact.payload.get());
			entry.slot = static_cast<std::uint32_t>(l.setPipelines.size());
			IndexMainBuilt(entry.slot, *built);
			l.setPipelines.push_back(artifact.payload);
			l.setSlots.push_back(RegisterLive(a_done.live, artifact.payload));
			l.usage.push_back(built->usage);
			l.constantTables.push_back(built->tables);
		});
		const auto admitted = static_cast<std::uint32_t>(l.setPipelines.size());
		if (!admitted)
			return;
		const auto published = PublishAdmitted(l, l.versions, admitted, "indirect pipeline sets", [&](SetVersion& a_version) {
			if (!ApplyClasses(a_version, admitted))
				return false;
			a_version.pipelines.assign(l.setPipelines.begin(), l.setPipelines.begin() + admitted);
			a_version.zGroupOf.assign(l.zGroupOf.begin(), l.zGroupOf.begin() + admitted);
			// A group's first pipeline is admitted before any other of it, so the groups below admitted are a prefix.
			const auto groups = static_cast<std::size_t>(std::ranges::lower_bound(l.zGroupFirst, admitted) - l.zGroupFirst.begin());
			a_version.zGroupFirst.assign(l.zGroupFirst.begin(), l.zGroupFirst.begin() + static_cast<std::ptrdiff_t>(groups));
			return true;
		}, [&](const PipelineKey& a_key) {
			if (const auto family = KeyFamily(a_key.rasterFlags); family != Api::ProgramFamily::Count)
				l.programFamilyCounters[static_cast<std::size_t>(family)].ready.fetch_add(1, std::memory_order_relaxed);
		});
		if (published == Versions<SetVersion>::PublishResult::Published && Diagnostics::Observe().parity)
			if (const auto version = l.versions.published.load())
				if (deviceGenerated)
					CheckClasses(*version);
	}

	void DrawPipelines::Impl::IndexMainBuilt(std::uint32_t a_index, const Built& a_built)
	{
		auto& l = lane;
		const auto [group, added] = l.zGroups.try_emplace(a_built.zKey, static_cast<std::uint32_t>(l.zGroupFirst.size()));
		if (added) {
			l.zGroupFirst.push_back(a_index);
			l.counters.zPipelines.fetch_add(1, std::memory_order_relaxed);
			if (a_built.zKey.pixel == 0)
				l.counters.zDepthOnly.fetch_add(1, std::memory_order_relaxed);
		}
		l.zGroupOf.push_back(group->second);
		// A deferred key draws only its range pipelines, which plain draws bind by handle, so it joins no state class.
		if (a_built.deferredOnly) {
			l.classOf.resize(std::max<std::size_t>(l.classOf.size(), std::size_t(a_index) + 1), kNoSetClass);
			return;
		}
		AdmitToClass(a_built, a_index);
	}

	void DrawPipelines::Impl::ReindexMainSet()
	{
		auto& l = lane;
		l.zGroupOf.clear();
		l.zGroupFirst.clear();
		l.zGroups.clear();
		l.classOf.clear();
		l.classMembers.clear();
		l.classIndex.clear();
		l.stateClasses.store(0, std::memory_order_relaxed);
		l.largestClass.store(0, std::memory_order_relaxed);
		l.counters.zPipelines.store(0, std::memory_order_relaxed);
		l.counters.zDepthOnly.store(0, std::memory_order_relaxed);
		for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(l.setPipelines.size()); ++i)
			IndexMainBuilt(i, *static_cast<const Built*>(l.setPipelines[i].get()));
	}

	void DrawPipelines::Impl::AdmitToClass(const Built& a_built, std::uint32_t a_index)
	{
		auto& l = lane;
		const auto [found, added] = l.classIndex.try_emplace(a_built.stateClass, static_cast<std::uint32_t>(l.classMembers.size()));
		const std::uint32_t c = found->second;
		if (added)
			l.classMembers.emplace_back();
		auto& members = l.classMembers[c];
		l.classOf.resize(std::max<std::size_t>(l.classOf.size(), std::size_t(a_index) + 1), kNoSetClass);
		l.classOf[a_index] = (c << kSetClassShift) | static_cast<std::uint32_t>(members.size());
		members.push_back(a_index);
		l.stateClasses.store(static_cast<std::uint32_t>(l.classMembers.size()), std::memory_order_relaxed);
		l.largestClass.store(std::max(l.largestClass.load(std::memory_order_relaxed), static_cast<std::uint32_t>(members.size())), std::memory_order_relaxed);
	}

	bool DrawPipelines::Impl::ApplyClasses(SetVersion& a_version, std::uint32_t a_admitted)
	{
		auto& l = lane;
		// Each state class gets its own sets and signatures, since a set's pipelines may differ only in their shaders.
		// Without device-generated commands the classes only count members.
		a_version.classes.resize(l.classMembers.size());
		for (std::size_t c = 0; c < l.classMembers.size(); ++c) {
			const auto& members = l.classMembers[c];
			auto& sets = a_version.classes[c];
			const auto count = static_cast<std::uint32_t>(std::ranges::lower_bound(members, a_admitted) - members.begin());
			for (std::uint32_t variant = 0; deviceGenerated && variant < kVariantCount; ++variant) {
				const auto handleOf = [&](std::uint32_t a_member) {
					return static_cast<const Built*>(l.setPipelines[members[a_member]].get())->pipelines[variant]->GetHandle();
				};
				const auto name = fmt::format("DCLF indirect pipelines class {}{}", c, variant == kDepthVariant ? " (depth)" : "");
				// Most classes hold few pipelines, so sets are sized to fit. Nothing else references this version, so an outgrown set is just remade.
				if (sets.sets[variant] && count > sets.capacity[variant]) {
					sets.signatures[variant] = {};
					sets.sets[variant] = {};
				}
				if (!sets.sets[variant])
					sets.capacity[variant] = std::min(std::bit_ceil(std::max(count, kFirstClassSetPipelines)), kMaxPipelines);
				if (!ApplyToSet(sets.sets[variant], sets.applied, count, sets.capacity[variant], name.c_str(), handleOf, [&] { return CreateSignature(sets, variant); }))
					return false;
				auto& written = sets.written[variant];
				for (auto m = static_cast<std::uint32_t>(written.size()); m < count; ++m)
					written.push_back(handleOf(m));
			}
			sets.applied = count;
		}
		a_version.classOf.assign(l.classOf.begin(), l.classOf.begin() + a_admitted);
		return true;
	}

	template <class Check>
	void DrawPipelines::Impl::CheckClassMembers(const SetVersion& a_version, std::uint32_t a_class, const std::vector<std::uint32_t>& a_members,
		std::vector<std::uint8_t>& a_seen, Check&& a_check)
	{
		const auto& sets = a_version.classes[a_class];
		const std::uint32_t applied = a_version.applied;
		auto builtOf = [&](std::uint32_t a_index) {
			return a_index < a_version.pipelines.size() ? static_cast<const Built*>(a_version.pipelines[a_index].get()) : nullptr;
		};
		const Built* initial = a_members.empty() ? nullptr : builtOf(a_members[0]);
		for (std::uint32_t i = 0; i < sets.applied && i < a_members.size(); ++i) {
			const std::uint32_t member = a_members[i];
			const Built* built = builtOf(member);
			a_check(member < applied && built, [&] { return fmt::format("class {} index {}: member {} past the version's {} pipelines", a_class, i, member, applied); });
			if (member >= applied || !built)
				continue;
			++a_seen[member];
			const std::uint32_t word = (a_class << kSetClassShift) | i;
			const std::uint32_t stored = member < a_version.classOf.size() ? a_version.classOf[member] : kNoSetClass;
			a_check(stored == word, [&] {
				return fmt::format("pipeline {} at class {} index {}: class word {:#x}, expected {:#x}", member, a_class, i, stored, word);
			});
			// The bug this guards against: a pipeline in a set whose initial pipeline has different fixed-function state.
			if (initial && i != 0) {
				KeyDifference fields;
				a_check(SameState(built->stateClass, initial->stateClass, &fields), [&] {
					return fmt::format("pipeline {} (class {} index {}) differs from the class's initial pipeline {}: {}", member, a_class, i, a_members[0], fields.fields);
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
		const std::uint32_t applied = a_version.applied;
		std::uint32_t logged = 0;
		auto check = [&](bool a_equal, auto&& a_describe) {
			if (a_equal) {
				parity.Check(true);
				return;
			}
			const std::string text = a_describe();
			parity.Check(false, [&] { return text; });
			if (logged++ < kMaxLoggedFailures)
				logger::warn("[DCLF] set class parity (version of {} pipelines, {} classes): {} <- SET CLASS", applied, a_version.classes.size(), text);
		};
		check(a_version.pipelines.size() == applied && a_version.classOf.size() == applied && a_version.classes.size() <= l.classMembers.size(),
			[&] { return fmt::format("the version holds {} pipelines and {} class words for {} applied, {} classes of the lane's {}", a_version.pipelines.size(),
					  a_version.classOf.size(), applied, a_version.classes.size(), l.classMembers.size()); });
		std::vector<std::uint8_t> seen(applied, 0);
		// Deferred keys are in no class, and count as their own members.
		std::uint64_t members = 0;
		std::vector<std::uint8_t> deferred(applied, 0);
		for (std::uint32_t g = 0; g < applied && g < a_version.pipelines.size(); ++g)
			if (static_cast<const Built*>(a_version.pipelines[g].get())->deferredOnly) {
				deferred[g] = 1;
				++members;
			}
		ankerl::unordered_dense::map<StateClassKey, std::uint32_t, StateClassHash, StateClassEqual> initials;
		for (std::uint32_t c = 0; c < a_version.classes.size() && c < l.classMembers.size(); ++c) {
			const auto& sets = a_version.classes[c];
			const auto& classMembers = l.classMembers[c];
			members += sets.applied;
			check(sets.applied <= classMembers.size() && sets.applied > 0, [&] {
				return fmt::format("class {} applies {} pipelines of its {} members", c, sets.applied, classMembers.size());
			});
			for (std::uint32_t v = 0; v < kVariantCount; ++v)
				check(sets.written[v].size() == sets.applied && sets.sets[v] && sets.signatures[v], [&] {
					return fmt::format("class {} variant {}: {} handles written for {} applied, set {}, signature {}", c, v, sets.written[v].size(), sets.applied,
						sets.sets[v] ? "made" : "missing", sets.signatures[v] ? "made" : "missing");
				});
			if (!classMembers.empty() && classMembers[0] < a_version.pipelines.size()) {
				const auto inserted = initials.try_emplace(static_cast<const Built*>(a_version.pipelines[classMembers[0]].get())->stateClass, c);
				check(inserted.second, [&] {
					const std::uint32_t other = inserted.first->second;
					return fmt::format("classes {} and {} have equal state (their initial pipelines {} and {})", other, c, l.classMembers[other][0], classMembers[0]);
				});
			}
			CheckClassMembers(a_version, c, classMembers, seen, check);
		}
		check(members == applied, [&] { return fmt::format("the classes apply {} pipelines in all, the version {}", members, applied); });
		for (std::uint32_t g = 0; g < applied; ++g)
			check(seen[g] == (deferred[g] ? 0 : 1), [&] {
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
				if (built->pulledColour && ReplayCapture::Enabled())
					ReplayCapture::NotePipeline(built->pulledColour->GetHandle(), { keyName, ReplayStageKey(ShaderPrograms::LightingStages(a_key)[3]),
						ReplayStageKey(ShaderPrograms::LightingStages(a_key)[5]) });
				continue;
			}
			// The Z-prepass plain-draw pipeline. Without a pixel stage it uses the depth-only vertex build. An alpha-tested one uses the
			// full stage's build that passes its pixel stage the texture indices (ShaderStageSpec::depthTex).
			const auto& zVertex = pulledPixel ? a_program->pulledDepthTexVertex : (!a_program->pulledDepthVertex.empty() ? a_program->pulledDepthVertex : a_program->pulledVertex);
			const std::size_t zVertexStage = pulledPixel ? 7 : (&zVertex != &a_program->pulledVertex ? 6 : 3);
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
			if (built->pulledDepth && ReplayCapture::Enabled())
				ReplayCapture::NotePipeline(built->pulledDepth->GetHandle(), { keyName + " depth",
					ReplayStageKey(ShaderPrograms::LightingStages(a_key)[zVertexStage]),
					pulledPixel ? ReplayStageKey(ShaderPrograms::LightingStages(a_key)[4]) : std::string{} });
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
		auto fail = [&](std::string_view a_why) {
			// Its objects are left out until a shader reload makes its programs again.
			PipelineManifest::Get().Forget(manifestTag, manifestIdentity);
			l.FailForGood(a_key);
			l.dirty = true;
			l.programFamilyCounters[f].failed.fetch_add(1, std::memory_order_relaxed);
			if (l.loggedFailures++ < kMaxLoggedFailures)
				logger::warn("[DCLF] {} pipeline {}: its objects {}: {}", familyEntry.name, DescribeKey(a_key), LeftOutPhrase(true), a_why);
			NoteDropped("pipelines", "a program family's pipeline cannot be built", fmt::format("{} pipeline {}", familyEntry.name, DescribeKey(a_key)));
		};
		bool programFailed = false;
		const auto own = ShaderPrograms::Get().FindFamily(family, a_key, *shader, &programFailed);
		if (programFailed)
			return fail("its program failed");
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
			// Another technique's program, such as the water mask's Stencil technique for a surface key.
			if (entry.contribution.programKey) {
				const auto programKey = entry.contribution.programKey(key);
				PipelineKey other = a_key;
				other.vertexDescriptor = programKey.vertexDescriptor;
				other.pixelDescriptor = programKey.pixelDescriptor;
				if (other.vertexDescriptor != a_key.vertexDescriptor || other.pixelDescriptor != a_key.pixelDescriptor) {
					range.program = ShaderPrograms::Get().FindFamily(family, other, *shader, &programFailed);
					if (programFailed)
						return fail(fmt::format("range {}'s program (VS {:08X} PS {:08X}) failed", entry.name, other.vertexDescriptor, other.pixelDescriptor));
					if (!range.program) {
						l.programWaiters[ShaderPrograms::Get().FamilyProgramId(family, other)].push_back(a_key);
						return;
					}
				}
			}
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
		if (!precompile.listedDeferred.contains(a_key))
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
			const auto& program = range.program ? *range.program : a_program;
			auto [vertex, pixel, pulledVertex, pulledPixel] = Parse<4>({ program.vertex, program.pixel, program.pulledVertex, program.pulledPixel });
			CheckPulledBindings(pulledVertex, false);
			CheckPulledBindings(pulledPixel, true);
			CheckVertexAttributes(program.vertexAttributes, a_key.vertexLayout);
			// The device-generated stages bind the registers the pulled ones read, so the commit resolves them for both.
			for (const auto variant : { kColorVariant, kDepthVariant }) {
				AddUsage(vertex, false, built->usage[variant]);
				AddUsage(pixel, true, built->usage[variant]);
			}
			PipelineDesc desc(a_zLayout, program.pulledVertex, program.pulledPixel, a_depthFormat);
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
			const auto& name = Extensions::DeferredRanges()[r].name;
			desc.Create(a_device, built->pulledDeferred[r], fmt::format("{} {} VS {:08X} PS {:08X} layout {:016X}", a_keyName, name, a_key.vertexDescriptor,
				a_key.pixelDescriptor, a_key.vertexLayout));
			if (!built->pulledDeferred[r])
				throw std::runtime_error(fmt::format("{} key: its {} pipeline was not created", a_keyName, name));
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
			// Effect pipelines have no Z-prepass pipeline.
			const auto* built = static_cast<const DrawPipelines::Impl::Built*>(version->pipelines[first].get());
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
			for (const auto& pipeline : static_cast<const DrawPipelines::Impl::Built*>(payload.get())->pulledDeferred)
				anyDeferred = anyDeferred || pipeline;
		state.colour.reserve(version->pipelines.size());
		state.depth.reserve(version->pipelines.size());
		for (const auto& payload : version->pipelines) {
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
		if (group >= version.zGroupFirst.size())
			return false;
		const auto& pulledDepth = static_cast<const DrawPipelines::Impl::Built*>(version.pipelines[version.zGroupFirst[group]].get())->pulledDepth;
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

	IndirectState FrameIndirectState()
	{
		const auto* catalog = FrameCatalog();
		return catalog ? GetIndirectState(*catalog) : IndirectState{};
	}
}
