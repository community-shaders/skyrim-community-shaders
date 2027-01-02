// Builds the main payload from a publication's tables and lookups, on the snapshot builder, one build at a time.

#include "EnginePorts/Textures/TextureFeedback.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/Zones.h"

namespace SceneRenderer::Draws
{
	namespace
	{
		void PackRowBlock(const ConstantBlock& a_block, const RowBlock& a_place, std::span<std::byte> a_out)
		{
			if (const std::size_t size = ConstantGroupSize(a_place.layout, a_place.places, a_place.group, a_place.first); size > a_out.size())
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("a constant block of {} bytes is past the {} its row has", size, a_out.size()));
			PackConstantGroup(a_block, a_place.layout, a_place.places, a_place.group, a_place.first, a_out);
		}

		/** @brief Which projected texture a pipeline reads at a pixel slot, or -1. */
		std::int32_t ProjectedSlot(bool a_projectedPipeline, std::uint32_t a_noiseSlot, std::uint32_t a_slot)
		{
			if (!a_projectedPipeline)
				return -1;
			if (a_noiseSlot != ~0u)
				return a_slot == a_noiseSlot ? Scene::FrameView::ProjectedTextures::kNoise : -1;
			for (std::size_t i = 0; i < Scene::FrameView::ProjectedTextures::kSlots.size(); ++i) {
				if (Scene::FrameView::ProjectedTextures::kSlots[i] == a_slot)
					return static_cast<std::int32_t>(i);
			}
			return -1;
		}

		// Smaller work stays on the builder's thread.
		constexpr std::size_t kMaterialFanoutMin = 512;
		constexpr std::size_t kMaterialGrain = 128;
		constexpr std::size_t kResyncGrain = 512;
	}

	void MainBuild::Run()
	{
		DCLF_ZONE("CS.DCLF.BuildMainPayload");
		{
			DCLF_ZONE("CS.DCLF.BuildMain.Reset");
			out.inputs = in;
			BeginRows();
		}
		PackPipelines();
		UpdateMaterialRows();
		BuildResidentRegion();
	}

	void MainBuild::BeginRows()
	{
		// The journals keep what the oldest backing lacks.
		rows.material.BeginBuild(in.materialRowsOldestContentEpoch);
		rows.pipeline.BeginBuild(in.pipelineRowsOldestContentEpoch);
		if (!rows.active || rows.identity != in.addresses.identity || rows.generation != in.tablesGeneration) {
			// The slots mean other things now.
			rows.material.Clear();
			rows.pipeline.Clear();
			rows.materials.clear();
			rows.pipelines.clear();
			rows.materialCursor = {};
			rows.lookupCursor = {};
			rows.active = true;
			rows.identity = in.addresses.identity;
			rows.generation = in.tablesGeneration;
			rows.productDirty.MarkEvery();
		}
		// New rows are marked whole: a write marks only what differs from the zeros here, and the GPU's new rows hold anything.
		if (const std::size_t held = rows.material.Size(), slots = tables.materials.size(); held < slots) {
			rows.material.Mutable().resize(slots);
			rows.material.MarkRange(held * kMaterialRowParts, (slots - held) * kMaterialRowParts);
		}
		// Shrinks with the pipeline table, so a reused slot starts unwritten and the part's next version can shrink too.
		if (const auto slots = tables.pipelines.size(); rows.pipeline.Size() > slots) {
			rows.pipeline.Mutable().resize(slots);
			rows.pipelines.resize(slots);
		}
		if (const std::size_t held = rows.pipeline.Size(), slots = tables.pipelines.size(); held < slots) {
			rows.pipeline.Mutable().resize(slots);
			rows.pipeline.MarkRange(held, slots - held);
		}
		rows.materials.resize(std::max(rows.materials.size(), tables.materials.size()));
		rows.pipelines.resize(std::max(rows.pipelines.size(), tables.pipelines.size()));
	}

	void MainBuild::PackPipelines()
	{
		setIndexOf.assign(tables.pipelines.size(), Lookups::kNone);
		static const std::array<std::uint64_t, 2> frameTextures = [] {
			std::array<std::uint64_t, 2> mask{};
			for (std::uint32_t t = 0; t < kTextureRegisters; ++t)
				if (Extensions::FrameTextureRegister(t))
					mask[t / 64] |= 1ull << (t % 64);
			return mask;
		}();
		TracyCZoneN(pipelinesZone, "CS.DCLF.BuildMain.Pipelines", true);
		for (std::size_t p = 0; p < tables.pipelines.size(); ++p) {
			if (!tables.PipelineUsed(p) || p >= lookups.pipelines.size())
				continue;
			const auto& entry = lookups.pipelines[p];
			if (entry.setIndex == Lookups::kNone || !(entry.key == tables.pipelines[p]))
				continue;
			setIndexOf[p] = entry.setIndex;
			// For the commit's check of the frame record.
			const auto& textures = entry.reflection->textures;
			for (std::size_t w = 0; w < textures.size(); ++w)
				out.frameRegisters[w] |= textures[w] & frameTextures[w];
			WritePipelineRow(static_cast<std::uint32_t>(p));
		}
		TracyCZoneEnd(pipelinesZone);
	}

	void MainBuild::WritePipelineRow(std::uint32_t p)
	{
		auto& state = rows.pipelines[p];
		const std::uint64_t vertexLayout = tables.pipelines[p].vertexLayout;
		const std::array<std::uint32_t, 6> key{ tables.pipelineBindingVersion[p], tables.techniqueFrame.shadowMaskFilter, lookups.pipelines[p].version,
			lookups.sharedVersion, static_cast<std::uint32_t>(vertexLayout), static_cast<std::uint32_t>(vertexLayout >> 32) };
		if (state.written && state.key == key)
			return;
		PipelineRow row;
		// Its one per-object bit is read only by Effect.hlsl, never by Lighting.hlsl.
		const auto& permutation = tables.permutations[p];
		// A ProjectedUV pass samples the shared projected textures.
		const bool projected = Projected(Extensions::FamilyRules(tables.pipelines[p].rasterFlags), tables.pipelines[p].passDescriptor);
		const std::uint32_t extra = permutation.extraShaderDescriptor |
		                            (projected && lookups.projectedDiffuseSRGB ? static_cast<std::uint32_t>(State::ExtraShaderDescriptors::ProjectedTextureIsSRGB) : 0u);
		// Permutation.hlsli's block.
		const std::uint32_t data[4] = { permutation.vertexShaderDescriptor, permutation.pixelShaderDescriptor, extra, permutation.extraFeatureDescriptor };
		static_assert(sizeof(data) == sizeof(State::PermutationCB));
		std::memcpy(row.bytes.data() + kPipelineRowPermutation, data, sizeof(data));
		auto& header = HeaderOf(row);
		const bool masked = tables.PassShadowMask(p);
		const std::uint32_t shadowMask = masked ? lookups.shadowMask : lookups.nullTexture;
		header.shadowMask = shadowMask == Lookups::kNone ? 0u : shadowMask;
		const std::uint32_t sampler = lookups.Sampler(0, masked ? tables.techniqueFrame.shadowMaskFilter : 0u);
		header.shadowMaskSampler = sampler == Lookups::kNone ? 0u : sampler;
		header.vertexLayout = vertexLayout;
		state.key = key;
		state.written = true;
		(void)rows.pipeline.Set(p, row);
	}

	void MainBuild::UpdateMaterialRows()
	{
		DCLF_ZONE("CS.DCLF.BuildMain.MaterialRows");
		const std::size_t count = std::min(tables.materials.size(), tables.materialSlotKey.size());
		std::vector<std::uint32_t> slots;
		if (rows.sharedVersion != lookups.sharedVersion || !rows.materialCursor.Continues(tables.materialLog, in.tablesGeneration) ||
			!rows.lookupCursor.Continues(lookups.materialLog, lookups.logGeneration)) {
			rows.sharedVersion = lookups.sharedVersion;
			rows.materialCursor.Restart(in.tablesGeneration);
			rows.lookupCursor.Restart(lookups.logGeneration);
			slots.resize(count);
			for (std::size_t m = 0; m < count; ++m)
				slots[m] = static_cast<std::uint32_t>(m);
		} else {
			const auto list = [&](const auto& a_named) {
				for (const std::uint32_t m : a_named)
					if (m < count)
						slots.push_back(m);
			};
			list(rows.materialCursor.Unread(tables.materialLog));
			list(rows.lookupCursor.Unread(lookups.materialLog));
			std::sort(slots.begin(), slots.end());
			slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
		}
		rows.materialCursor.Advance(tables.materialLog);
		rows.lookupCursor.Advance(lookups.materialLog);

		std::vector<MaterialWrite> writes(slots.size());
		const auto write = [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.BuildMain.MaterialRowShards");
			for (std::size_t n = a_begin; n < a_end; ++n)
				writes[n] = WriteMaterialRow(slots[n]);
		};
		if (slots.size() >= kMaterialFanoutMin) {
			for (const std::uint32_t m : slots)
				rows.material.PrepareWrites(m, 1);
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.BuildMain.MaterialRows", slots.size(), kMaterialGrain, write);
		} else {
			write(0, slots.size());
		}
		// The journal and the list are single-threaded.
		for (std::size_t n = 0; n < slots.size(); ++n) {
			if (!writes[n].changed)
				continue;
			// An animated effect moves one part, not the whole row.
			rows.material.MarkParts(slots[n], writes[n].parts, kMaterialRowParts);
			rows.productDirty.Mark(slots[n]);
		}
	}

	MainBuild::MaterialWrite MainBuild::WriteMaterialRow(std::uint32_t m)
	{
		auto& state = rows.materials[m];
		const auto& slotKey = tables.materialSlotKey[m];
		const Lookups::Material* lookup = m < lookups.materials.size() ? &lookups.materials[m] : nullptr;
		// No member has a material whose textures are not resolved.
		if (!slotKey.first || !lookup || !lookup->resolved || lookup->key != slotKey) {
			const bool held = state.written;
			state = {};
			return { held, 0 };
		}
		const std::array<std::uint32_t, 3> key{ m < tables.materialVersion.size() ? tables.materialVersion[m] : 0u, lookup->version, lookups.sharedVersion };
		if (state.written && state.key == key)
			return {};
		MaterialRow row;
		PackMaterialBlocks(m, row);
		auto& header = HeaderOf(row);
		PackMaterialTextures(m, header);
		PackMaterialSamplers(m, header);
		state.key = key;
		state.written = true;
		return { true, rows.material.WriteParts(m, row, kMaterialRowParts) };
	}

	void MainBuild::PackMaterialBlocks(std::uint32_t m, MaterialRow& a_row) const
	{
		const auto& material = tables.materials[m];
		const std::uint32_t pass = tables.materialSlotKey[m].second;
		PackRowBlock(material.vs, MaterialBlockOf(material.kind, pass, false), std::span(a_row.bytes.data() + kMaterialRowVS, kMaterialRowVSBytes));
		PackRowBlock(material.ps, MaterialBlockOf(material.kind, pass, true), std::span(a_row.bytes.data() + kMaterialRowPS, kMaterialRowPSBytes));
	}

	void MainBuild::PackMaterialTextures(std::uint32_t m, MaterialRowHeader& a_header) const
	{
		const auto& material = tables.materials[m];
		const auto& lookup = lookups.materials[m];
		const std::uint32_t pass = tables.materialSlotKey[m].second;
		const auto& family = Extensions::FamilyRulesOfKind(material.kind);
		const bool projected = Projected(family, pass);
		a_header.feedbackTenancy = tables.materialTenancy[m];
		a_header.slot = m;
		a_header.feedbackRef = DCLF::TextureFeedback::Ref();
		a_header.featureFlags = material.featureFlags;
		a_header.heightBounds = lookup.heightBounds;
		// A character-light pass reads the frame's kCharacterLightRegister instead of t11, so t11 gets the null texture.
		const std::uint32_t textureWritten = material.textureWritten & ~(MaterialSources::FrameCharacterLight(pass) ? 1u << kCharacterLightMaterialRegister : 0u);
		// The material's textures, else a projected technique's, else the null texture.
		for (std::uint32_t t = 0; t < kPixelTextureSlots; ++t) {
			if (t == kShadowMaskSlot)
				continue;
			std::uint32_t index = lookups.nullTexture;
			if ((textureWritten >> t) & 1)
				index = lookup.textureIndex[t];
			else if (const auto slot = ProjectedSlot(projected, family.projectedNoiseSlot, t); slot >= 0)
				index = lookups.projectedTextures[slot];
			a_header.textures[t] = index == kInvalidIndex ? 0u : index;
		}
		for (std::uint32_t f = 0; f < Extensions::kFeatureTextureSlots; ++f) {
			const std::uint32_t index = material.featureTextures[f] ? lookup.featureIndex[f] : lookups.nullTexture;
			a_header.features[f] = index == kInvalidIndex ? 0u : index;
		}
	}

	void MainBuild::PackMaterialSamplers(std::uint32_t m, MaterialRowHeader& a_header) const
	{
		const auto& material = tables.materials[m];
		const std::uint32_t pass = tables.materialSlotKey[m].second;
		const auto& family = Extensions::FamilyRulesOfKind(material.kind);
		const bool projected = Projected(family, pass);
		// The technique gives the filter modes a material leaves unwritten.
		const auto techniqueModes = TechniqueFilterModes(Extensions::PortRules(material.kind).techniqueRows ? (pass >> 24) & 0x3f : 0u);
		for (std::uint32_t sampler = 0; sampler < kSamplerRegisters; ++sampler) {
			if (sampler == kShadowMaskSlot)
				continue;
			std::uint32_t address = 0, filter = 0;
			if (sampler == kTerrainVTSamplerSlot) {
				// Only Lighting techniques write this mode. A material may have a texture at the slot, but reads it with another sampler.
				filter = techniqueModes[sampler];
			} else if ((material.textureWritten >> sampler) & 1) {
				address = material.addressModes[sampler];
				filter = material.filterModes[sampler] != kUnwrittenFilterMode ? material.filterModes[sampler] : techniqueModes[sampler];
			} else if (ProjectedSlot(projected, family.projectedNoiseSlot, sampler) >= 0) {
				address = 3;  // SetupGeometry: wrap, anisotropic (engine notes: samplers)
				filter = 1;
			} else if (material.filterModes[sampler] != kUnwrittenFilterMode) {
				// A slot the material sets modes for without a texture: a frame texture's sampler (water's refraction, SSR).
				address = material.addressModes[sampler];
				filter = material.filterModes[sampler];
			}
			if (filter == kUnwrittenFilterMode)
				filter = 0;
			const auto index = lookups.Sampler(address, filter);
			a_header.samplers[sampler] = index == kInvalidIndex ? 0u : index;
		}
	}

	// The resident region keeps draw inputs across frames.
	void MainBuild::BuildResidentRegion()
	{
		TracyCZoneN(residentRegionZone, "CS.DCLF.BuildMain.ResidentRegion", true);
		// Decals past the range wait for its growth. One past the scene's buffers keeps its slot with a blank input, since cutting the
		// range would drop every later decal while the set claims them.
		for (std::uint32_t group = 0; group < kDecalGroups; ++group)
			decalCount[group] = std::min(tables.rangeCount[group], in.addresses.sequenceDecals);
		{
			DCLF_ZONE("CS.DCLF.BuildMain.Region.Entries");
			UpdateRegionEntries();
		}
		{
			DCLF_ZONE("CS.DCLF.BuildMain.Region.PipelineSet");
			FollowPipelineSet();
		}
		{
			DCLF_ZONE("CS.DCLF.BuildMain.Region.Publish");
			PublishRegion();
		}
		TracyCZoneEnd(residentRegionZone);
	}

	bool MainBuild::RegionEligible(std::uint32_t o) const
	{
		if (o >= tables.objects.size())
			return false;
		const auto& object = tables.objects[o];
		if (object.flags & kObjectFree)
			return false;
		const std::uint32_t group = ObjectDecalGroup(object.flags);
		// Its group's range needs every slot written, so a decal that cannot draw keeps its entry. OrderDecals logs every move of the ordinal.
		if (group && (o >= tables.rangeOrdinal.size() || tables.rangeOrdinal[o] >= decalCount[group - 1]))
			return false;
		if (!group && ((object.flags & kObjectShadowOnly) || !ObjectFits(tables, o, in.addresses.fit)))
			return false;
		if (!Bound(object))
			return true;
		// RegionEntry reads both tables unchecked.
		if (object.pipelineIndex >= tables.pipelines.size() || object.geometryIndex >= tables.geometries.size())
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("object {} names pipeline slot {} and geometry slot {} past the scene's tables", o, object.pipelineIndex, object.geometryIndex));
		const auto& geometry = tables.geometries[object.geometryIndex];
		return group || (geometry.vertexAddress && geometry.indexAddress);
	}

	bool MainBuild::Readable(std::uint32_t o) const
	{
		const auto& object = tables.objects[o];
		const auto& geometry = tables.geometries[object.geometryIndex];
		if (!geometry.vertexAddress || !geometry.indexAddress)
			return false;
		const bool needsStream = IsStreamObject(tables, o) || PositionInSecondStream(tables.pipelines[object.pipelineIndex].vertexLayout);
		return !needsStream || StreamGeometry(tables, o, in.addresses.streamBuffer) != ~0u;
	}

	std::uint16_t MainBuild::RegionEntry(std::uint32_t o, DrawInput& a_input) const
	{
		const auto& object = tables.objects[o];
		if (ObjectDecalGroup(object.flags) && !ObjectFits(tables, o, in.addresses.fit)) {
			a_input = DecalBlank(o);
			return 0;
		}
		const std::uint32_t setIndex = Bound(object) ? setIndexOf[object.pipelineIndex] : Lookups::kNone;
		// An undrawable decal is still an input, drawn with zero counts. Without bindings an object is only a candidate for the depth culling.
		const bool decal = ObjectDecalGroup(object.flags) != 0;
		const std::uint32_t ordinal = decal ? tables.rangeOrdinal[o] : 0u;
		const std::uint32_t ranges = DrawnRangesOf(tables, o);
		// The coordinator puts an object in the set only once everything its draw reads is there.
		const bool drawable = setIndex != Lookups::kNone && InSet(o) && Readable(o);
		if (drawable && (object.materialIndex > kRowMaterialMask || object.pipelineIndex >= (1u << (32 - kRowPipelineShift))))
			::RenderGraph::Fatal("Drawcall Limit Fix",
				fmt::format("material slot {} or pipeline slot {} past an input's row fields", object.materialIndex, object.pipelineIndex));
		a_input = { drawable ? setIndex : 0u, drawable ? RowsOf(object.pipelineIndex, object.materialIndex) : 0u, object.geometryIndex,
			drawable ? object.flags | kInputDrawable : object.flags,
			{ MainMaskOf(tables, o) }, o, ordinal, ranges, StreamGeometry(tables, o, in.addresses.streamBuffer) };
		SetFadeRow(a_input, objectRoots, tables, o);
		if (!drawable)
			return 0;
		return decal ? kRegionDecal : static_cast<std::uint16_t>(RangeDraws(ranges));
	}

	void MainBuild::RegionSetDraws(std::uint32_t i, std::uint16_t a_draws)
	{
		auto& r = region;
		r.undrawable += (a_draws ? 0 : 1) - (r.drawsOf[i] ? 0 : 1);
		r.draws = r.draws - RegionDraws(r.drawsOf[i]) + RegionDraws(a_draws);
		r.decals = r.decals - (r.drawsOf[i] == kRegionDecal ? 1 : 0) + (a_draws == kRegionDecal ? 1 : 0);
		r.drawsOf[i] = a_draws;
	}

	DrawInput MainBuild::DecalBlank(std::uint32_t o) const
	{
		const auto& object = tables.objects[o];
		// The ranges word names the decal's slots, each a zero-count draw.
		return { 0, 0, object.geometryIndex, object.flags, { MainMaskOf(tables, o) }, o, tables.rangeOrdinal[o],
			o < tables.drawnRanges.size() ? tables.drawnRanges[o] : 0u };
	}

	void MainBuild::RegionRemove(std::uint32_t o)
	{
		auto& r = region;
		const std::uint32_t i = r.EntryOf(o);
		if (i == kNoRegion || !(r.sideOf[i] & kSideMain))
			return;
		r.undrawable -= r.drawsOf[i] ? 0 : 1;
		r.draws -= RegionDraws(r.drawsOf[i]);
		r.decals -= r.drawsOf[i] == kRegionDecal ? 1 : 0;
		if (r.sideOf[i] & kSideShadow) {
			// Only the shadow build's words stay.
			r.drawsOf[i] = 0;
			r.sideOf[i] = kSideShadow;
			DrawInput entry = r.inputs.Get()[i];
			ClearMainPart(entry);
			r.inputs.Set(i, entry);
			return;
		}
		r.RemoveEntry(o);
	}

	void MainBuild::RegionUpsert(std::uint32_t o)
	{
		auto& r = region;
		if (!RegionEligible(o)) {
			RegionRemove(o);
			return;
		}
		r.Cover(tables.objects.size());
		std::uint32_t i = r.indexOf[o];
		if (i == kNoRegion || !(r.sideOf[i] & kSideMain)) {
			// A shadow-only entry takes the main part too.
			if (i == kNoRegion)
				i = r.AddEntry(o, DrawInput{}, kSideMain);
			else
				r.sideOf[i] |= kSideMain;
			++r.undrawable;
		}
		RegionWrite(i, o);
	}

	void MainBuild::RegionWrite(std::uint32_t i, std::uint32_t o)
	{
		auto& r = region;
		DrawInput fresh{};
		RegionSetDraws(i, RegionEntry(o, fresh));
		DrawInput entry = r.inputs.Get()[i];
		SetMainPart(entry, fresh);
		r.inputs.Set(i, entry);
	}

	void MainBuild::UpdateRegionEntries()
	{
		auto& r = region;
		// Once per publication, by whichever build writes first (main or shadow).
		r.Begin(in.inputsOldestContentEpoch);
		const std::array<bool, kResyncReasons> reasons{ !r.cursor.Continues(tables.changeLog, in.tablesGeneration), r.indexOf.size() > tables.objects.size(), r.fit != in.addresses.fit };
		const bool resync = std::find(reasons.begin(), reasons.end(), true) != reasons.end();
		if (resync) {
			for (std::size_t k = 0; k < reasons.size(); ++k)
				out.residentResyncReasons |= reasons[k] ? 1u << k : 0u;
			r.Reset();
			r.fit = in.addresses.fit;
			r.decalCount = decalCount;
			r.cursor.Restart(in.tablesGeneration);
			r.indexOf.assign(tables.objects.size(), kNoRegion);
			r.setIndexOf = setIndexOf;
			++out.residentResyncs;
			ResyncRegion();
		} else {
			constexpr std::uint32_t kInputCauses = kChangeBindings | kChangeSkin | kChangeGeometry | kChangeMembership;
			for (const auto& change : r.cursor.Unread(tables.changeLog))
				if (change.causes & kInputCauses)
					RegionUpsert(change.slot);
			// Stream row indices count from the geometry slots.
			if (const std::size_t base = in.addresses.streamBuffer ? tables.geometries.size() : 0; base != r.streamBase) {
				for (const auto& row : tables.streamRows)
					if (row.object != Api::VertexStreamRow::kNoObject && row.object < tables.objects.size())
						RegionUpsert(row.object);
			}
			// Retake the decals between the old and new counts.
			if (r.decalCount != decalCount) {
				++out.residentDecalRetakes;
				for (std::uint32_t o = 0; o < tables.rangeOrdinal.size() && o < tables.objects.size(); ++o) {
					const std::uint32_t ordinal = tables.rangeOrdinal[o];
					const std::uint32_t group = ordinal != ~0u ? ObjectDecalGroup(tables.objects[o].flags) : 0;
					if (group && ordinal >= std::min(r.decalCount[group - 1], decalCount[group - 1]) &&
						ordinal < std::max(r.decalCount[group - 1], decalCount[group - 1]))
						RegionUpsert(o);
				}
				r.decalCount = decalCount;
			}
		}
		r.streamBase = in.addresses.streamBuffer ? tables.geometries.size() : 0;
		r.cursor.Advance(tables.changeLog);
	}

	void MainBuild::ResyncRegion()
	{
		auto& r = region;
		const std::size_t count = tables.objects.size();
		std::vector<std::uint8_t> eligible(count, 0);
		std::vector<std::uint16_t> draws(count, 0);
		std::vector<DrawInput> entries(count);
		auto& executor = ::RenderGraph::Frame::SharedExecutor();
		executor.ParallelFor("CS.DCLF.BuildMain.Region.Resync", count, kResyncGrain, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.BuildMain.Region.ResyncShards");
			for (std::size_t n = a_begin; n < a_end; ++n) {
				const auto o = static_cast<std::uint32_t>(n);
				if (!RegionEligible(o))
					continue;
				eligible[n] = 1;
				DrawInput fresh{};
				draws[n] = RegionEntry(o, fresh);
				SetMainPart(entries[n], fresh);
			}
		});
		// In slot order.
		std::size_t held = 0;
		for (std::size_t n = 0; n < count; ++n)
			held += eligible[n];
		r.drawsOf.assign(held, 0);
		r.sideOf.assign(held, kSideMain);
		r.inputs.Mutable().resize(held);
		std::uint32_t i = 0;
		for (std::size_t n = 0; n < count; ++n) {
			const auto o = static_cast<std::uint32_t>(n);
			if (!eligible[n])
				continue;
			r.indexOf[o] = i;
			++r.undrawable;
			RegionSetDraws(i, draws[n]);
			++i;
		}
		// One journal resync for all of them.
		r.inputs.PrepareWrites(0, held);
		auto& list = r.inputs.Mutable();
		executor.ParallelFor("CS.DCLF.BuildMain.Region.Scatter", count, kResyncGrain, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.BuildMain.Region.ScatterShards");
			for (std::size_t n = a_begin; n < a_end; ++n)
				if (eligible[n])
					list[r.indexOf[n]] = entries[n];
		});
		r.inputs.Resync();
	}

	void MainBuild::FollowPipelineSet()
	{
		auto& r = region;
		const auto at = [](const std::vector<std::uint32_t>& a_indices, std::size_t a_pipeline) { return a_pipeline < a_indices.size() ? a_indices[a_pipeline] : Lookups::kNone; };
		std::vector<std::uint8_t> moved(tables.pipelines.size(), 0);
		bool any = false;
		for (std::size_t p = 0; p < moved.size(); ++p)
			if (at(setIndexOf, p) != at(r.setIndexOf, p))
				moved[p] = any = true;
		r.setIndexOf = setIndexOf;
		if (!any)
			return;
		for (std::uint32_t i = 0; i < r.sideOf.size(); ++i) {
			if (!(r.sideOf[i] & kSideMain))
				continue;
			const std::uint32_t o = r.inputs.Get()[i].objectIndex;
			if (const auto& object = tables.objects[o]; Bound(object) && moved[object.pipelineIndex])
				RegionWrite(i, o);
		}
	}

	void MainBuild::PublishRegion()
	{
		auto& r = region;
		if (DCLF::Diagnostics::Observe().parity) {
			out.objectState.assign(tables.objects.size(), kObjectStateAbsent);
			for (std::uint32_t o = 0; o < tables.objects.size(); ++o) {
				const auto& object = tables.objects[o];
				if (object.flags & kObjectFree)
					continue;
				if (!r.MainHolds(o)) {
					if (!Bound(object))
						out.objectState[o] = kObjectStateUnbound;
					continue;
				}
				const std::uint16_t draws = r.drawsOf[r.EntryOf(o)];
				out.objectState[o] = draws == kRegionDecal ? kObjectStateDecal :
				                     draws                 ? kObjectStateDrawable :
				                     !Bound(object)        ? kObjectStateUnbound :
				                     !InSet(o)             ? kObjectStateWaiting :
				                                             kObjectStateUndrawable;
			}
		}
		out.residentUndrawable = static_cast<std::uint32_t>(r.undrawable);
		out.residentDraws = static_cast<std::uint32_t>(r.draws);
		out.decalsDrawn += static_cast<std::uint32_t>(r.decals);
	}

	void MainBuild::Finish(std::shared_ptr<const StreamViews> a_streams)
	{
		DCLF_ZONE("CS.DCLF.BuildMain.Finish");
		out.geometryDraws.slots = a_streams->geometries;
		out.streams = std::move(a_streams);
		TracyCZoneN(streamRowsZone, "CS.DCLF.BuildMain.StreamRows", true);
		AppendStreamRows(tables, in.addresses.streamBuffer, out.geometryDraws);
		if (in.addresses.streamBuffer)
			out.streamRows = tables.streamRows;
		TracyCZoneEnd(streamRowsZone);
		out.materialRows = rows.material.View();
		out.pipelineRows = rows.pipeline.View();
		TracyCZoneN(textureListZone, "CS.DCLF.BuildMain.TextureList", true);
		auto& dirty = rows.productDirty;
		if (!dirty.cursor.Continues(tables.materialLog, in.tablesGeneration)) {
			dirty.MarkEvery();
			dirty.cursor.Restart(in.tablesGeneration);
		} else {
			for (const std::uint32_t m : dirty.cursor.Unread(tables.materialLog))
				dirty.Mark(m);
		}
		dirty.cursor.Advance(tables.materialLog);
		Extensions::BuildPayloadProducts({ rows, tables, dirty.list, dirty.every, nullptr, in.tablesGeneration }, rows.products, out.products);
		rows.products = out.products;
		dirty.Clear();
		TracyCZoneEnd(textureListZone);
	}
}
