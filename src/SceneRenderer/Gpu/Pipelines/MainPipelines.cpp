// The main set: Z-prepass and colour pipelines of Lighting and program family keys, from request to the state epochs bind.

// volk must precede every Vulkan header.

#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "Utils/SpirvPerVertex.h"
#include "Utils/Zones.h"

#include "RenderGraph/Fatal.h"

#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesImpl.h"
#include "SceneRenderer/Render/Dropped.h"

namespace SceneRenderer
{
	namespace
	{
		// Toward the camera, in the depth format's smallest steps.
		constexpr float kFocusMarkDepthBias = 8.0f;

		/**
		 * @brief Stops the game when a stage declares a variable at another place than ConstantPlaces gives, where the scene's rows are packed.
		 * A variable that no table names reads zero.
		 */
		void CheckConstantPlaces(std::initializer_list<const SpirvReflection*> a_modules, bool a_pixel, const PipelineKey& a_key)
		{
			static std::atomic<std::uint32_t> logged{ 0 };
			const std::uint8_t kind = Extensions::FamilyRules(a_key.rasterFlags).kind;
			const auto& space = Extensions::MaterialSpaceOf(kind);
			const auto names = kind ? (a_pixel ? space.ps.names : space.vs.names) : LightingNames(a_pixel);
			const auto places = ConstantPlaces(a_key, a_pixel);
			for (const auto* module : a_modules) {
				for (const auto& member : module->blockMembers) {
					if (member.block != "PerTechnique" && member.block != "PerMaterial" && member.block != "PerGeometry")
						continue;
					const auto variable = static_cast<std::size_t>(std::find(names.begin(), names.end(), member.name) - names.begin());
					if (variable == names.size()) {
						if (logged.fetch_add(1, std::memory_order_relaxed) < kMaxLoggedFailures)
							logger::warn("[DCLF] Constant places: {} {} member {} is no engine variable (VS {:08X} PS {:08X}), so it reads zero", a_pixel ? "PS" : "VS",
								member.block, member.name, a_key.vertexDescriptor, a_key.pixelDescriptor);
					} else if (member.offset != places[variable] * 4u) {
						const auto shader = kind ? Extensions::MaterialPorts()[kind].name : std::string_view("Lighting");
						::RenderGraph::Fatal("Drawcall Limit Fix",
							fmt::format("The {} shader's {} stage holds the constant {} ({}) at byte {}, but its value is written at byte {}. An edited shader must keep "
										"the place of every material constant: undo the edit or install the shaders of this version again (VS {:08X} PS {:08X})",
								shader, a_pixel ? "pixel" : "vertex", member.name, member.block, member.offset, places[variable] * 4u, a_key.vertexDescriptor,
								a_key.pixelDescriptor));
					}
				}
			}
		}

		/** @brief Refuses a program that reads a constant register neither a draw's rows nor the frame record give. */
		void CheckConstantRegisters(const RegisterUsage& a_usage)
		{
			constexpr std::uint32_t rows = (1u << kPerTechnique) | (1u << kPerMaterial) | (1u << kPerGeometry) | (1u << 4);
			constexpr std::uint32_t frame = (1u << kSharedDataRegister) | (1u << kFeatureDataRegister) | (1u << kPerFrameVertexRegister);
			const std::uint32_t vertex = a_usage.vertexConstants & ~(rows | frame | (1u << kFrameFogRegister));
			const std::uint32_t pixel = a_usage.pixelConstants & ~(rows | frame | (1u << 3) | (1u << kFrameLightingRegister));
			if (vertex || pixel)
				throw std::runtime_error(fmt::format("it reads constant registers no draw is given (VS b{:04X} PS b{:04X})", vertex, pixel));
		}

		/** @brief Refuses a depth stage that reads a frame texture only a colour commit's frame record has. */
		void CheckDepthTextures(const RegisterUsage& a_usage)
		{
			for (std::uint32_t t = 0; t < kTextureRegisters; ++t)
				if (((a_usage.textures[t / 64] >> (t % 64)) & 1) && Extensions::FrameTextureRegister(t) && !Extensions::DepthFrameTextureRegister(t))
					throw std::runtime_error(fmt::format("its depth stage reads t{}, which the depth pass is not given", t));
		}
	}

	inline namespace DrawPipelinesDetail
	{
		// Pass-wide blocks come from the pass's block table, b0/b1/b2/b4 from the draw's pushed addresses, the rest from the frame record.
		std::vector<rhi::LayoutBindingRange> MainLayoutRanges(bool a_pulled)
		{
			// A pulled draw reads its rows itself.
			auto fromRow = [](rhi::LayoutBindingRange a_range) { return RangeFrom(a_range, 0, kDrawPushPipelineRow); };
			auto rowBlockWord = [](std::uint32_t a_register, bool a_pixel) {
				switch (a_register) {
				case 1:
					return a_pixel ? kDrawPushMaterialPS : kDrawPushMaterialRow;
				case 4:
					return kDrawPushPermutation;
				default:
					return kDrawPushPipelineRow;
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
						// Not a pushed address: address-sourced blocks lower to raw pointer loads.
						mainRanges.push_back(FrameBlockRange(0, b, 1, stage, block++));
					} else if (r <= 2 || r == 4) {
						if (!a_pulled)
							mainRanges.push_back(PushedRange(b, stage, 0, rowBlockWord(r, pixel)));
					} else {
						mainRanges.push_back(FromFrameRecord(LayoutRange(b, 1, stage, address, frame + 8 * std::size_t{ r })));
					}
				}
			}
			// t0-t15 and the features' textures come from the material row, but the shadow mask t14 from the pipeline row. The rest from the frame record.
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

		std::vector<rhi::LayoutBindingRange> ComputeLayoutRanges(rhi::ShaderStage a_stage)
		{
			auto ranges = MainLayoutRanges(true);
			std::erase_if(ranges, [&](const rhi::LayoutBindingRange& a_range) { return a_range.visibility != a_stage; });
			for (auto& range : ranges)
				range.visibility = rhi::ShaderStage::Compute;
			return ranges;
		}
	}

	void DrawPipelines::PostUsedKeys(std::vector<PipelineKey> a_keys)
	{
		impl->usedSlot.Post(std::make_unique<std::vector<PipelineKey>>(std::move(a_keys)));
		WakePipelineLane();
	}

	void DrawPipelines::WarmLighting(const PipelineKey& a_key)
	{
		impl->completions->warmRequests.Push(a_key);
		WakePipelineLane();
	}

	bool DrawPipelines::Impl::MainInputsIn(const FrameInput& a_input, const PipelineKey& a_key) const
	{
		if (!a_input.lighting || !a_input.states || !a_input.frontCCW || a_input.targets.colorCount == 0 || a_input.targets.depth == DXGI_FORMAT_UNKNOWN)
			return false;
		const auto family = KeyFamily(a_key.rasterFlags);
		if (family == Api::ProgramFamily::Count)
			return true;
		if (!a_input.familySource[static_cast<std::size_t>(family)])
			return false;
		if (!Extensions::FamilyRules(a_key.rasterFlags).deferredRanges)
			return true;
		const auto ranges = Extensions::DeferredDrawsOf(a_key).ranges;
		for (std::uint32_t r = 0; r < Api::kDeferredRanges; ++r)
			if (((ranges >> r) & 1u) && !a_input.deferredTargets[r].read)
				return false;
		return true;
	}

	DrawPipelines::Impl::PipelineSpec DrawPipelines::Impl::MainSpec(const FrameInput& a_input, const PipelineKey& a_key) const
	{
		const auto family = KeyFamily(a_key.rasterFlags);
		const bool member = family != Api::ProgramFamily::Count;
		const auto keyName = member ? std::string_view(Extensions::ProgramFamilyOf(family).keyName) : std::string_view("lighting");
		PipelineSpec spec;
		spec.id = fmt::format("dclf.{}.{:08X}.{:08X}.{:08X}.{:X}.{:016X}", keyName, a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.passDescriptor, a_key.rasterFlags,
			a_key.vertexLayout);
		spec.what = fmt::format("{}: {}", member ? std::string_view(Extensions::ProgramFamilyOf(family).name) : std::string_view("Lighting"), DescribeKey(a_key));
		spec.shader = member ? static_cast<const RE::BSShader*>(a_input.familySource[static_cast<std::size_t>(family)]) : a_input.lighting;
		spec.programs = { ProgramId::Of(a_key) };
		spec.line = MainManifestLine(a_key, a_input.targets, *a_input.frontCCW);
		if (member && Extensions::FamilyRules(a_key.rasterFlags).deferredRanges) {
			AddDeferred(a_input, a_key, spec);
			return spec;
		}
		const std::uint32_t stateBits = EngineStateBitsOf(a_key);
		std::string stateError;
		auto state = EngineStateOf(*a_input.states, stateBits, stateError);
		if (!stateError.empty()) {
			spec.error = fmt::format("the engine's state {:05X} cannot be built: {}", stateBits, stateError);
			return spec;
		}
		// An opaque key takes only the blend.
		if (!RasterStateBits(a_key.rasterFlags))
			state = EngineState{ .blend = state.blend };
		spec.build = [device = device, layout = layout->GetHandle(), zLayout = zLayout->GetHandle(), key = a_key, formats = a_input.targets, state,
						 frontCCW = *a_input.frontCCW](const ProgramList& a_programs) {
			const auto own = a_programs.front()->ForBuild();
			return Build(device, layout, zLayout, key, own, formats, state, frontCCW);
		};
		return spec;
	}

	std::optional<ProgramId> DrawPipelines::Impl::FindPrograms(const PipelineSpec& a_spec, ProgramList& a_programs, ProgramFailure& a_failure)
	{
		// Every program is asked for at once, so none waits for another's compile.
		std::optional<ProgramId> missing;
		for (const auto& id : a_spec.programs) {
			a_programs.push_back(ShaderPrograms::Get().Find(id, *a_spec.shader, a_failure));
			if (a_failure.failed)
				return std::nullopt;
			if (!a_programs.back() && !missing)
				missing = id;
		}
		return missing;
	}

	DrawPipelines::Impl::Counters* DrawPipelines::Impl::KindCounters(const PipelineKey& a_key)
	{
		const auto family = KeyFamily(a_key.rasterFlags);
		return family != Api::ProgramFamily::Count ? &lane.programFamilyCounters[static_cast<std::size_t>(family)] : nullptr;
	}

	void DrawPipelines::Impl::TryRequest(const PipelineKey& a_key)
	{
		auto& l = lane;
		if (!l.Wants(a_key))
			return;
		if (!l.input || !MainInputsIn(*l.input, a_key)) {
			l.blocked.push_back(a_key);
			return;
		}
		Request(l, a_key, MainSpec(*l.input, a_key), completions->main);
	}

	void DrawPipelines::Impl::AdmitLane()
	{
		auto& l = lane;
		AdmitFinished(l, completions->main, [&](const PipelineKey& a_key, Entry& a_entry, LivePipeline a_pipeline) {
			a_entry.setIndex = l.set.Add(std::move(a_pipeline));
			IndexMainBuilt(a_entry.setIndex);
			++l.versions.serial;
			if (const auto since = l.usedSince.find(a_key); since != l.usedSince.end()) {
				const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - since->second).count());
				l.usedSince.erase(since);
				l.waits.fetch_add(1, std::memory_order_relaxed);
				if (micros > l.longestWaitMicros.load(std::memory_order_relaxed))
					l.longestWaitMicros.store(micros, std::memory_order_relaxed);
			}
		});
		l.resident.store(static_cast<std::uint32_t>(l.set.pipelines.size() - l.set.freeIndices.size()), std::memory_order_relaxed);
	}

	template <class Key, class Hash, class E, class Release>
	void DrawPipelines::Impl::TakeUsed(PipelineFamily<Key, Hash, E>& a_family, const std::vector<Key>& a_used, Release&& a_release)
	{
		ankerl::unordered_dense::set<Key, Hash> before(a_used.begin(), a_used.end());
		std::swap(before, a_family.used);
		for (const auto& key : before) {
			if (a_family.used.contains(key))
				continue;
			const auto found = a_family.entries.find(key);
			// A failed key keeps its verdict. The build of one still building is dropped when it comes in, a parked key when it is retried.
			if (found == a_family.entries.end() || found->second.failed)
				continue;
			const auto entry = std::move(found->second);
			a_family.entries.erase(found);
			if (entry.Built())
				a_release(entry);
		}
		for (const auto& key : a_family.used)
			if (!before.contains(key))
				TryRequest(key);
	}

	void DrawPipelines::Impl::TakeUsedKeys()
	{
		const auto used = usedSlot.Take();
		if (!used)
			return;
		auto& l = lane;
		TakeUsed(l, *used, [&](const Entry& a_entry) { ReleaseIndex(a_entry.setIndex); });
		std::erase_if(l.usedSince, [&](const auto& a_since) { return !l.used.contains(a_since.first); });
		if (!warmUp.pending.load(std::memory_order_relaxed)) {
			const auto now = std::chrono::steady_clock::now();
			for (const auto& key : l.used)
				if (const auto entry = l.entries.find(key); entry == l.entries.end() || (!entry->second.Built() && !entry->second.failed))
					l.usedSince.try_emplace(key, now);
		}
		l.refractionUsed = std::ranges::any_of(l.used, [](const PipelineKey& a_key) { return RasterRefraction(a_key.rasterFlags); });
		l.refractionLinesUsed = std::ranges::any_of(l.used, [](const PipelineKey& a_key) { return RasterRefractionLines(a_key.rasterFlags); });
	}

	void DrawPipelines::Impl::TakeUsedShadowKeys()
	{
		if (const auto used = usedShadowSlot.Take())
			TakeUsed(lane.shadow, *used, [&](const Entry& a_entry) {
				auto& s = lane.shadow;
				s.set.Remove(a_entry.setIndex);
				++s.releases;
				++s.versions.serial;
				lane.dirty = true;
			});
	}

	void DrawPipelines::Impl::TakeUsedOwnKeys()
	{
		auto& l = lane;
		for (std::size_t i = 0; i < usedForwardSlots.size(); ++i)
			if (auto used = usedForwardSlots[i].Take())
				l.usedForward[i] = std::move(*used);
		std::vector<OwnKey> used;
		for (const auto& keys : l.usedForward)
			for (const auto& key : keys)
				used.push_back({ .kind = OwnKey::Kind::Forward, .forward = key });
		for (std::uint32_t f = 0; f < kDrawFamilyLanes; ++f)
			if (familyUsed[f].load(std::memory_order_acquire))
				used.push_back({ .kind = OwnKey::Kind::DrawFamily, .which = f });
		// A key has the target's format, so its first use waits for the target's import.
		if (const auto* input = l.input.get(); input && input->refractionFormat != DXGI_FORMAT_UNKNOWN) {
			const auto use = [&](std::uint32_t a_lines) {
				used.push_back({ .kind = OwnKey::Kind::Refraction, .which = a_lines, .format = input->refractionFormat, .writeMask = input->refractionWriteMask });
			};
			if (l.refractionUsed)
				use(0);
			if (l.refractionLinesUsed)
				use(1);
		}
		if (used == l.own.lastUsed)
			return;
		l.dirty = true;  // the catalog has the used ones
		TakeUsed(l.own, used, [&](const OwnEntry&) { ++l.versions.serial; });
		l.own.lastUsed = std::move(used);
	}

	void DrawPipelines::Impl::TakeWarmRequests()
	{
		completions->warmRequests.Drain([&](PipelineKey&& a_key) {
			if (const auto& input = lane.input; input && MainInputsIn(*input, a_key))
				(void)AddWarmUp(MainSpec(*input, a_key));
		});
	}

	void DrawPipelines::Impl::ReleaseIndex(std::uint32_t a_index)
	{
		auto& l = lane;
		const std::uint32_t group = std::exchange(l.zGroupOf[a_index], kNone);
		if (l.zGroupFirst[group] == a_index) {
			// Every member holds the group's pipelines.
			const auto other = std::ranges::find(l.zGroupOf, group);
			if (other != l.zGroupOf.end()) {
				l.zGroupFirst[group] = static_cast<std::uint32_t>(other - l.zGroupOf.begin());
			} else {
				l.zGroups.erase(l.set.At(a_index)->zKey);
				l.zGroupFirst[group] = kNone;
				l.freeZGroups.push_back(group);
			}
		}
		l.set.Remove(a_index);
		++l.versions.serial;
		l.dirty = true;
	}

	void DrawPipelines::Impl::IndexMainBuilt(std::uint32_t a_index)
	{
		auto& l = lane;
		const auto [group, added] = l.zGroups.try_emplace(l.set.At(a_index)->zKey, kNone);
		if (added) {
			if (l.freeZGroups.empty()) {
				group->second = static_cast<std::uint32_t>(l.zGroupFirst.size());
				l.zGroupFirst.push_back(a_index);
			} else {
				group->second = l.freeZGroups.back();
				l.freeZGroups.pop_back();
				l.zGroupFirst[group->second] = a_index;
			}
		}
		if (l.zGroupOf.size() <= a_index)
			l.zGroupOf.resize(std::size_t(a_index) + 1, kNone);
		l.zGroupOf[a_index] = group->second;
	}

	void DrawPipelines::Impl::ReindexMainSet()
	{
		auto& l = lane;
		l.zGroupOf.assign(l.set.pipelines.size(), kNone);
		l.zGroupFirst.clear();
		l.freeZGroups.clear();
		l.zGroups.clear();
		for (std::uint32_t i = 0; i < l.set.pipelines.size(); ++i)
			if (l.set.At(i))
				IndexMainBuilt(i);
		++l.versions.serial;
	}

	void DrawPipelines::Impl::BuildPulledColour(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const StageBinary& a_vertex,
		const StageBinary& a_pixel, const PipelineDesc& a_colour, std::string_view a_name, rhi::PipelinePtr& a_out)
	{
		CheckPulledBindings(a_vertex.Reflection(), false);
		CheckPulledBindings(a_pixel.Reflection(), true, true);
		PipelineDesc plain = a_colour;
		plain.SetStages(a_zLayout, a_vertex, a_pixel);
		plain.Create(a_device, a_out, a_name);
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildForwardOrDecal(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout,
		const PipelineKey& a_key, const ShaderProgram& a_program, const TargetFormats& a_targets, const EngineState& a_state, bool a_frontCCW)
	{
		const auto keyName = Extensions::ProgramFamilyOf(KeyFamily(a_key.rasterFlags)).keyName;
		const auto &vertex = a_program[StageRole::PushedVertex].Reflection(), &pixel = a_program[StageRole::PushedPixel].Reflection();
		const std::uint32_t decalGroup = RasterDecalGroup(a_key.rasterFlags);
		if (!RasterForward(a_key.rasterFlags) && decalGroup != 1 && decalGroup != 2)
			throw std::runtime_error(fmt::format("an {} key without the forward or a decal group's state", keyName));
		CheckBindings(vertex, false);
		CheckBindings(pixel, true);
		CheckVertexAttributes(a_program.vertexAttributes, a_key.vertexLayout);
		auto built = std::make_shared<Built>();
		RegisterUsage usage;
		AddUsage(vertex, false, usage);
		AddUsage(pixel, true, usage);
		CheckConstantRegisters(usage);
		CheckConstantPlaces({ &vertex }, false, a_key);
		CheckConstantPlaces({ &pixel }, true, a_key);
		built->reflection = std::make_shared<const PipelineReflection>(PipelineReflection{ usage.textures });
		built->SetFamilyZKey(a_key, a_program);
		PipelineDesc desc(a_layout, a_program[StageRole::PushedVertex], a_program[StageRole::PushedPixel], a_targets.depth);
		desc.MainRaster(a_key, a_state, a_frontCCW);
		desc.raster.rs.fill = RasterWireframe(a_key.rasterFlags) ? rhi::FillMode::Wireframe : rhi::FillMode::Solid;
		desc.blend.bs = a_state.blend;
		if (decalGroup) {
			desc.depth.ds.depthEnable = true;
			desc.depth.ds.depthWrite = false;
			desc.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
			desc.Colours(a_targets);
			desc.KeepUnwritten(pixel.outputLocations);
		} else {
			desc.ForwardDepth(a_key.rasterFlags);
			desc.ForwardColours(a_targets, WritesTaaMask(a_key.rasterFlags, pixel));
		}
		// D3D12 has only the pulled pipelines.
		if (!DrawPipelines::Get().impl->d3d12)
			desc.Create(a_device, built->pipelines[kColorVariant], fmt::format("{} color", keyName));
		BuildPulledColour(a_device, a_zLayout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], desc, fmt::format("{} pulled color", keyName), built->pulledColour);
		// The decal depth pass draws the opaque group, which writes depth.
		if (decalGroup == 1) {
			desc.depth.ds.depthWrite = true;
			desc.targets = {};
			desc.blend = {};
			desc.blend.bs.numAttachments = 0;
			BuildPulledColour(a_device, a_zLayout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], desc, fmt::format("{} pulled depth", keyName), built->pulledDecalDepth);
		}
		return built;
	}

	namespace
	{
		/** @brief As a compute store does: no blending, and every channel written. */
		bool WritesPlainly(const rhi::RenderTargets& a_targets, const rhi::BlendState& a_blend)
		{
			if (a_targets.count != 8 || a_blend.alphaToCoverage)
				return false;
			for (std::uint32_t i = 0; i < a_targets.count; ++i) {
				const auto& attachment = a_blend.attachments[a_blend.numAttachments ? std::min(i, a_blend.numAttachments - 1) : 0u];
				if (attachment.enable || attachment.writeMask != rhi::ColorWriteEnable::All)
					return false;
			}
			return true;
		}
	}

	std::shared_ptr<const DrawPipelines::Impl::ZPipelines> DrawPipelines::Impl::ZPipelinesOf(rhi::Device a_device, const ZPipelineKey& a_key, const PipelineDesc& a_depth,
		const StageBinary& a_stage, DXGI_FORMAT a_depthFormat, const std::string& a_name)
	{
		// Build workers only. One that finds its key's pipelines being made waits for them.
		struct Place
		{
			std::mutex lock;
			std::weak_ptr<const ZPipelines> pipelines;
		};
		struct Places
		{
			std::mutex lock;
			ankerl::unordered_dense::map<ZPipelineKey, std::shared_ptr<Place>, ZPipelineKeyHash> byKey;
		};
		// Never destroyed: builds may still run while the process tears down.
		static auto* places = new Places;
		const auto place = [&] {
			const std::lock_guard lock(places->lock);
			auto& found = places->byKey[a_key];
			if (!found)
				found = std::make_shared<Place>();
			return found;
		}();
		const std::lock_guard lock(place->lock);
		if (auto held = place->pipelines.lock())
			return held;
		auto made = std::make_shared<ZPipelines>();
		a_depth.Create(a_device, made->depth, fmt::format("{} pulled depth", a_name));
		made->stage = a_stage.WithoutBytes();
		made->raster = a_depth.raster;
		made->depthFormat = a_depthFormat;
		// The focus marks redraw a focus target's members over the main depth and set the stencil to target index + 1, as Main::RenderDepth does for
		// the shadow mask's focus test. The bias keeps a member's pixels passing when another vertex build of it wrote that depth.
		PipelineDesc mark = a_depth;
		mark.depth.ds.depthEnable = true;
		mark.depth.ds.depthWrite = false;
		mark.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
		mark.depth.ds.stencilEnable = true;
		mark.depth.ds.stencilReadMask = 0xFF;
		mark.depth.ds.stencilWriteMask = 0xFF;
		mark.depth.ds.front = { rhi::StencilOp::Keep, rhi::StencilOp::Keep, rhi::StencilOp::Replace, rhi::CompareOp::Always };
		mark.depth.ds.back = mark.depth.ds.front;
		mark.raster.rs.depthBias -= kFocusMarkDepthBias;
		mark.Create(a_device, made->mark, fmt::format("{} pulled focus mark", a_name));
		place->pipelines = made;
		return made;
	}

	void DrawPipelines::Impl::BuildFoliage(rhi::Device a_device, const ShaderProgram& a_program, const PipelineDesc& a_depth, const std::string& a_keyName, Built& a_built)
	{
		const auto& impl = *DrawPipelines::Get().impl;
		CheckPulledBindings(a_program[StageRole::FoliageIdVertex].Reflection(), false);
		CheckPulledBindings(a_program[StageRole::FoliageIdPixel].Reflection(), true);
		CheckPulledBindings(a_program[StageRole::FoliagePose].Reflection(), false);
		CheckPulledBindings(a_program[StageRole::FoliageLight].Reflection(), true);
		std::span<const std::byte> idPixelStage = a_program[StageRole::FoliageIdPixel];
		std::vector<std::uint32_t> perVertex;
		if (!::RenderGraph::Backend::IsD3D12()) {
			perVertex = Util::Spirv::PerVertexWithoutFlat({ reinterpret_cast<const std::uint32_t*>(idPixelStage.data()), idPixelStage.size() / sizeof(std::uint32_t) });
			idPixelStage = std::as_bytes(std::span<const std::uint32_t>(perVertex));
		}
		PipelineDesc ids = a_depth;
		ids.SetStages(impl.zLayout->GetHandle(), a_program[StageRole::FoliageIdVertex], idPixelStage);
		// Of leaf faces at the same place, the colour draw (EQUAL) shows the last. The ID kept must be that one's.
		ids.depth.ds.depthFunc = rhi::CompareOp::LessEqual;
		ids.Colour(kFamilyIdFormat);
		ids.Create(a_device, a_built.foliageIds, fmt::format("{} foliage IDs", a_keyName));
		const auto compute = [&](const StageBinary& a_stage, const rhi::PipelineLayoutPtr& a_layout, rhi::PipelinePtr& a_out, const char* a_what) {
			const rhi::SubobjLayout layout{ a_layout->GetHandle() };
			const rhi::SubobjShader stage{ rhi::ShaderStage::Compute, { a_stage.data(), static_cast<std::uint32_t>(a_stage.size()) }, "main" };
			const rhi::PipelineStreamItem items[] = { rhi::Make(layout), rhi::Make(stage) };
			const std::string label = fmt::format("DCLF {} foliage {}", a_keyName, a_what);
			rhi::vulkan::set_pipeline_statistics_label(label.c_str());
			const auto result = a_device.CreatePipeline(items, static_cast<std::uint32_t>(std::size(items)), a_out);
			rhi::vulkan::set_pipeline_statistics_label(nullptr);
			if (result != rhi::Result::Ok || !a_out)
				throw std::runtime_error(fmt::format("the foliage {} pipeline was not created ({})", a_what, static_cast<int>(result)));
		};
		compute(a_program[StageRole::FoliagePose], impl.foliagePoseLayout, a_built.foliagePose, "pose");
		compute(a_program[StageRole::FoliageLight], impl.foliageLightLayout, a_built.foliageLight, "lighting");
		a_built.zKey.foliage = a_program[StageRole::FoliageIdVertex].Hash() ^ std::rotl(a_program[StageRole::FoliageIdPixel].Hash(), 1);
	}

	org::services::PipelinePayload DrawPipelines::Impl::Build(rhi::Device a_device, rhi::PipelineLayoutHandle a_layout, rhi::PipelineLayoutHandle a_zLayout, PipelineKey a_key,
		const ShaderProgram& a_program, TargetFormats a_targets, EngineState a_state, bool a_frontCCW)
	{
		if (KeyFamily(a_key.rasterFlags) != Api::ProgramFamily::Count)
			return BuildForwardOrDecal(a_device, a_layout, a_zLayout, a_key, a_program, a_targets, a_state, a_frontCCW);
		DCLF_ZONE("CS.DCLF.Pipelines.BuildMain");
		const auto &vertex = a_program[StageRole::PushedVertex].Reflection(), &pixel = a_program[StageRole::PushedPixel].Reflection(), &depthPixel = a_program[StageRole::PushedDepthPixel].Reflection();
		CheckBindings(vertex, false);
		CheckBindings(pixel, true);
		CheckBindings(depthPixel, true);
		CheckPulledBindings(a_program[StageRole::Vertex].Reflection(), false);
		CheckPulledBindings(a_program[StageRole::DepthPixel].Reflection(), true);
		CheckVertexAttributes(a_program.vertexAttributes, a_key.vertexLayout);
		auto built = std::make_shared<Built>();
		const bool pulledPixel = a_program[StageRole::DepthPixel].DefersDepth();
		RegisterUsage colourUsage;
		AddUsage(vertex, false, colourUsage);
		AddUsage(pixel, true, colourUsage);
		CheckConstantRegisters(colourUsage);
		// Drawn after the deferred composite, on targets of its own (ForwardColours). Its depth variant is never drawn.
		const bool forward = RasterForward(a_key.rasterFlags);
		if (!forward) {
			RegisterUsage depthUsage;
			AddUsage(vertex, false, depthUsage);
			AddUsage(depthPixel, true, depthUsage);
			CheckConstantRegisters(depthUsage);
			CheckDepthTextures(depthUsage);
		}
		CheckConstantPlaces({ &vertex }, false, a_key);
		CheckConstantPlaces({ &pixel, &depthPixel }, true, a_key);
		built->reflection = std::make_shared<const PipelineReflection>(PipelineReflection{ colourUsage.textures });
		// An opaque-group decal writes depth in the decal depth pass, a blended one writes none, and a multi-index layer writes depth from its colour
		// draw after its host is shaded.
		const std::uint32_t decalGroup = RasterDecalGroup(a_key.rasterFlags);
		// A terrain key has the engine's blend but no decal depth. Its colour variant tests as Terrain Blending's replay does: group 1 LESS_EQUAL with
		// writes, group 2 EQUAL.
		const std::uint32_t terrainGroup = RasterTerrainGroup(a_key.rasterFlags);
		const bool engineDepth = RasterStateBits(a_key.rasterFlags) && terrainGroup == 0;
		const std::string keyName = fmt::format("vs {:08X} ps {:08X} flags {:08X} runtime {:08X} {:08X}", a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.rasterFlags,
			a_key.runtimeVertex, a_key.runtimePixel);
		// D3D12 has only the pulled pipelines.
		const bool pushed = !DrawPipelines::Get().impl->d3d12;

		PipelineDesc colour(a_layout, a_program[StageRole::PushedVertex], a_program[StageRole::PushedPixel], a_targets.depth);
		colour.MainRaster(a_key, a_state, a_frontCCW);
		colour.blend.bs = a_state.blend;
		if (forward) {
			colour.ForwardDepth(a_key.rasterFlags);
			colour.ForwardColours(a_targets, WritesTaaMask(a_key.rasterFlags, pixel));
		} else {
			// Colour tests EQUAL against DCLF's Z-prepass: LESS_EQUAL would light foliage fragments the prepass's alpha test discarded. Decals keep
			// LESS_EQUAL because their bias never passes EQUAL.
			colour.depth.ds.depthEnable = true;
			colour.depth.ds.depthWrite = decalGroup == 3 || terrainGroup == 1;
			colour.depth.ds.depthFunc = (engineDepth || terrainGroup == 1) ? rhi::CompareOp::LessEqual : rhi::CompareOp::Equal;
			colour.Colours(a_targets);
		}
		if (pushed)
			colour.Create(a_device, built->pipelines[kColorVariant], fmt::format("{} color", keyName));
		const std::string_view kind = forward ? "forward" : terrainGroup ? "terrain" :
		                                                decalGroup       ? "decal" :
		                                                                   "main";
		BuildPulledColour(a_device, a_zLayout, a_program[StageRole::Vertex], a_program[StageRole::Pixel], colour, fmt::format("Lighting {} {} pulled color", kind, keyName),
			built->pulledColour);

		PipelineDesc depth(a_layout, a_program[StageRole::PushedVertex], a_program[StageRole::PushedDepthPixel], a_targets.depth);
		depth.MainRaster(a_key, a_state, a_frontCCW);
		depth.depth.ds.depthEnable = true;
		depth.depth.ds.depthWrite = !forward && decalGroup != 2;
		depth.depth.ds.depthFunc = engineDepth ? rhi::CompareOp::LessEqual : rhi::CompareOp::Less;
		// Only the first person's depth draws are pushed, which leave out forward keys and decals.
		if (pushed && !forward && !decalGroup)
			depth.Create(a_device, built->pipelines[kDepthVariant], fmt::format("{} depth", keyName));
		// The Z-prepass plain-draw pipeline. Without a pixel stage it uses the depth-only vertex build, else the build that passes its pixel stage the
		// texture indices (ShaderStageSpec::depthTex).
		const auto& zVertex = a_program[pulledPixel ? StageRole::DepthTexVertex : StageRole::DepthVertex];
		const StageBinary zPixel = pulledPixel ? a_program[StageRole::DepthPixel] : StageBinary{};
		CheckPulledBindings(zVertex.Reflection(), false);
		depth.SetStages(a_zLayout, zVertex, zPixel);
		const auto& raster = depth.raster.rs;
		built->zKey = {
			.vertex = zVertex.Hash(),
			.pixel = pulledPixel ? zPixel.Hash() : 0,
			.cull = static_cast<std::uint32_t>(raster.cull),
			.depthWrite = depth.depth.ds.depthWrite ? 1u : 0u,
			.depthFunc = static_cast<std::uint32_t>(depth.depth.ds.depthFunc),
			.depthBias = std::bit_cast<std::uint32_t>(raster.depthBias),
			.depthBiasClamp = std::bit_cast<std::uint32_t>(raster.depthBiasClamp),
			.slopeScaledDepthBias = std::bit_cast<std::uint32_t>(raster.slopeScaledDepthBias),
			.terrainNear = terrainGroup == 1 ? 1u : 0u,
			.topology = static_cast<std::uint32_t>(depth.topology),
		};
		built->z = ZPipelinesOf(a_device, built->zKey, depth, zVertex, a_targets.depth, keyName);
		// The Z key names the stages, so its groups hold either only pipelines that write IDs or none.
		if (FoliageVisibility::KeyDrawsIds(a_key) && WritesPlainly(colour.targets.rt, colour.blend.bs))
			BuildFoliage(a_device, a_program, depth, keyName, *built);
		return built;
	}

	void DrawPipelines::Impl::AddDeferred(const FrameInput& a_input, const PipelineKey& a_key, PipelineSpec& a_spec) const
	{
		const auto draws = Extensions::DeferredDrawsOf(a_key);
		if (!draws.ranges) {
			a_spec.error = "no deferred range draws it";
			return;
		}
		std::array<DeferredRangeBuild, Api::kDeferredRanges> ranges{};
		for (std::uint32_t r = 0; r < Api::kDeferredRanges; ++r) {
			if (!((draws.ranges >> r) & 1u))
				continue;
			const auto& entry = Extensions::DeferredRanges()[r];
			auto& range = ranges[r];
			range.drawn = true;
			// Another technique's program, such as the water mask's Stencil for a surface key, or the surface's while the camera is under water.
			const auto programOf = [&](Api::ProgramKey (*a_programKey)(const Api::ProgramKey&)) -> std::uint32_t {
				if (!a_programKey)
					return 0;
				const auto wanted = a_programKey(a_key);
				auto other = a_spec.programs.front();
				other.descriptors.vertex = wanted.vertexDescriptor;
				other.descriptors.pixel = wanted.pixelDescriptor;
				if (other == a_spec.programs.front())
					return 0;
				a_spec.programs.push_back(other);
				return static_cast<std::uint32_t>(a_spec.programs.size() - 1);
			};
			range.program = programOf(entry.programKey);
			range.alternate = programOf(entry.alternateKey);
			Api::DeferredRangeState wanted{};
			if (!entry.state(a_key, wanted)) {
				a_spec.error = fmt::format("range {} has no state for it", entry.name);
				return;
			}
			range.twoSided = wanted.twoSided;
			std::string stateError;
			range.state = DeferredStateOf(*a_input.states, wanted, stateError);
			if (!stateError.empty()) {
				a_spec.error = fmt::format("the engine's state for range {} (blend [{}][{}][{}][{}], depth {}, stencil {}) cannot be built: {}", entry.name, wanted.blendMode,
					wanted.alphaToCoverage, wanted.writeMode, wanted.blendExtra, wanted.depthMode, wanted.stencilMode, stateError);
				return;
			}
			range.targets = a_input.deferredTargets[r];
		}
		a_spec.build = [device = device, zLayout = zLayout->GetHandle(), key = a_key, ranges, depth = a_input.targets.depth, frontCCW = *a_input.frontCCW](
						   const ProgramList& a_programs) {
			ProgramList own;
			for (const auto& program : a_programs)
				own.push_back(std::make_shared<const ShaderProgram>(program->ForBuild()));
			return BuildDeferred(device, zLayout, key, own, ranges, depth, frontCCW);
		};
	}

	org::services::PipelinePayload DrawPipelines::Impl::BuildDeferred(rhi::Device a_device, rhi::PipelineLayoutHandle a_zLayout, const PipelineKey& a_key,
		const ProgramList& a_programs, const std::array<DeferredRangeBuild, Api::kDeferredRanges>& a_ranges, DXGI_FORMAT a_depthFormat, bool a_frontCCW)
	{
		const auto keyName = Extensions::ProgramFamilyOf(KeyFamily(a_key.rasterFlags)).keyName;
		const auto& own = *a_programs.front();
		auto built = std::make_shared<Built>();
		RegisterUsage usage;
		CheckConstantPlaces({ &own[StageRole::PushedVertex].Reflection() }, false, a_key);
		CheckConstantPlaces({ &own[StageRole::PushedPixel].Reflection() }, true, a_key);
		built->SetFamilyZKey(a_key, own);
		built->deferredStencil = Extensions::DeferredDrawsOf(a_key).stencilRef;
		for (std::uint32_t r = 0; r < Api::kDeferredRanges; ++r) {
			const auto& range = a_ranges[r];
			if (!range.drawn)
				continue;
			const auto& name = Extensions::DeferredRanges()[r].name;
			const auto create = [&](const ShaderProgram& a_from, rhi::PipelinePtr& a_into, std::string_view a_use) {
				const auto &vertex = a_from[StageRole::PushedVertex].Reflection(), &pixel = a_from[StageRole::PushedPixel].Reflection(), &pulledPixel = a_from[StageRole::Pixel].Reflection();
				CheckBindings(vertex, false);
				CheckBindings(pixel, true);
				CheckPulledBindings(a_from[StageRole::Vertex].Reflection(), false);
				CheckPulledBindings(pulledPixel, true);
				CheckVertexAttributes(a_from.vertexAttributes, a_key.vertexLayout);
				// The unpulled stages bind the registers the pulled ones read, so the commit resolves them for both.
				AddUsage(vertex, false, usage);
				AddUsage(pixel, true, usage);
				PipelineDesc desc(a_zLayout, a_from[StageRole::Vertex], a_from[StageRole::Pixel], a_depthFormat);
				desc.raster.rs.cull = range.twoSided ? rhi::CullMode::None : rhi::CullMode::Back;
				desc.raster.rs.frontCCW = a_frontCCW;
				desc.depth.ds = range.state.depthStencil;
				desc.blend.bs = range.state.blend;
				desc.blend.bs.independentBlend = true;
				for (std::uint32_t i = 0; i < range.targets.count; ++i)
					desc.targets.rt.formats[desc.targets.rt.count++] = range.targets.formats[i];
				desc.blend.bs.numAttachments = desc.targets.rt.count;
				desc.KeepUnwritten(pulledPixel.outputLocations);
				desc.Create(a_device, a_into, fmt::format("{} {}{} VS {:08X} PS {:08X} layout {:016X}", keyName, name, a_use, a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.vertexLayout));
				if (!a_into)
					throw std::runtime_error(fmt::format("{} key: its {}{} pipeline was not created", keyName, name, a_use));
			};
			create(*a_programs[range.program], built->pulledDeferred[r], "");
			if (range.alternate)
				create(*a_programs[range.alternate], built->pulledDeferredAlternate[r], " alternate");
		}
		CheckConstantRegisters(usage);
		built->reflection = std::make_shared<const PipelineReflection>(PipelineReflection{ usage.textures });
		return built;
	}

	IndirectState GetIndirectState(const PipelineCatalog& a_catalog)
	{
		const auto& pipelines = DrawPipelines::Get();
		const auto& impl = *pipelines.impl;
		IndirectState state;
		if (!IndirectStateValid(a_catalog)) {
			state.version = a_catalog.setVersion;  // for the pipelines with no index
			return state;
		}
		auto version = std::static_pointer_cast<const DrawPipelines::Impl::SetVersion>(a_catalog.setVersion);
		state.zGroups = version->zGroupOf;
		using Built = DrawPipelines::Impl::Built;
		const auto handleOf = [](const rhi::PipelinePtr& a_pipeline) { return a_pipeline ? a_pipeline->GetHandle() : rhi::PipelineHandle{}; };
		const auto depthOf = [](const Built& a_built) { return a_built.z ? a_built.z->depth->GetHandle() : rhi::PipelineHandle{}; };
		// Free indices and groups get null handles, which keeps the arrays by index.
		const Built none{};
		const auto builtAt = [&](std::uint32_t a_index) -> const Built& {
			const auto* built = a_index < version->pipelines.size() ? static_cast<const Built*>(version->pipelines[a_index].get()) : nullptr;
			return built ? *built : none;
		};
		state.zPipelines.reserve(version->zGroupFirst.size());
		state.zAlphaTested.reserve(version->zGroupFirst.size());
		for (const auto first : version->zGroupFirst) {
			const auto& built = builtAt(first);
			state.zPipelines.push_back(depthOf(built));  // effect pipelines have none
			state.zAlphaTested.push_back(built.zKey.pixel != 0 ? 1 : 0);
			state.zMarkPipelines.push_back(built.z ? built.z->mark->GetHandle() : rhi::PipelineHandle{});
			state.zFoliageIds.push_back(handleOf(built.foliageIds));
		}
		const auto count = static_cast<std::uint32_t>(version->pipelines.size());
		// Without a deferred family's key these stay empty.
		bool anyDeferred = false;
		for (std::uint32_t i = 0; i < count; ++i)
			for (const auto& pipeline : builtAt(i).pulledDeferred)
				anyDeferred = anyDeferred || pipeline;
		for (auto* handles : { &state.plainColour, &state.plainDepth, &state.colour, &state.depth })
			handles->reserve(count);
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& built = builtAt(i);
			state.colour.push_back(handleOf(built.pipelines[kColorVariant]));
			state.depth.push_back(handleOf(built.pipelines[kDepthVariant]));
			state.plainColour.push_back(handleOf(built.pulledColour));
			state.foliagePose.push_back(handleOf(built.foliagePose));
			state.foliageLight.push_back(handleOf(built.foliageLight));
			if (built.foliageLight)
				state.foliageFrontCCW = built.z->raster.rs.frontCCW;
			state.plainDepth.push_back(built.pulledDecalDepth ? built.pulledDecalDepth->GetHandle() : depthOf(built));
			if (anyDeferred)
				for (std::size_t r = 0; r < Api::kDeferredRanges; ++r) {
					const auto& alternate = built.pulledDeferredAlternate[r];
					state.deferred[r].push_back(handleOf(built.pulledDeferred[r]));
					state.deferredAlternate[r].push_back(handleOf(alternate ? alternate : built.pulledDeferred[r]));
					state.deferredStencil[r].push_back(built.deferredStencil[r]);
				}
		}
		state.zLayout = impl.zLayout->GetHandle();
		if (impl.foliagePoseLayout && impl.foliageLightLayout) {
			state.foliagePoseLayout = impl.foliagePoseLayout->GetHandle();
			state.foliageLightLayout = impl.foliageLightLayout->GetHandle();
		}
		state.zDrawSignature = impl.zDrawSignature->GetHandle();
		state.colourDrawSignature = impl.boundRowsDrawSignature ? impl.boundRowsDrawSignature->GetHandle() : state.zDrawSignature;
		if (a_catalog.refraction.pipeline && impl.shadowLayout && impl.shadowDrawSignature) {
			state.refraction = (*static_cast<const rhi::PipelinePtr*>(a_catalog.refraction.pipeline.get()))->GetHandle();
			if (a_catalog.refractionLines.pipeline)
				state.refractionLines = (*static_cast<const rhi::PipelinePtr*>(a_catalog.refractionLines.pipeline.get()))->GetHandle();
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
		const auto* version = static_cast<const DrawPipelines::Impl::SetVersion*>(a_catalog.setVersion.get());
		return version && !version->pipelines.empty() && DrawPipelines::Get().impl->layout;
	}

	std::vector<std::uint32_t> ZGroupsOf(const PipelineCatalog& a_catalog)
	{
		return IndirectStateValid(a_catalog) ? static_cast<const DrawPipelines::Impl::SetVersion*>(a_catalog.setVersion.get())->zGroupOf : std::vector<std::uint32_t>{};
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
		return built && built->z;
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
			for (const auto first : version->zGroupFirst) {
				if (first >= version->pipelines.size() || !version->pipelines[first])
					continue;
				const auto& built = *static_cast<const Impl::Built*>(version->pipelines[first].get());
				if (!built.z)
					continue;
				const auto& z = *built.z;
				try {
					const auto stage = z.stage.ForBuild();
					Impl::PipelineDesc desc(DrawPipelines::Get().impl->zLayout->GetHandle(), stage, a_pixel, z.depthFormat);
					desc.raster = z.raster;
					desc.topology = static_cast<rhi::PrimitiveTopology>(built.zKey.topology);
					desc.depth.ds.depthEnable = true;
					desc.depth.ds.depthWrite = false;
					desc.depth.ds.depthFunc = rhi::CompareOp::Equal;
					desc.Colour(a_target);
					desc.Create(a_device, out.pipelines.emplace_back(z.depth->GetHandle(), rhi::PipelinePtr{}).second, "object picture");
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
