// The main epochs' commit on the render thread.
#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/SunVolume.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Readback/CountReadback.h"
#include "SceneRenderer/Render/Readback/FoliageDemand.h"
#include "SceneRenderer/Render/Resources/DepthPyramids.h"
#include "SceneRenderer/Render/Resources/FrameRecords.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Zones.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/TapErrors.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace SceneRenderer
{
	static_assert(Draws::FrameConstantRowOffset(Extensions::kFrameConstantRowFirst) == Draws::kExtrasPixelFrameOffset + sizeof(ExtrasFrame::projectedGlobals),
		"Core's first frame constant row is not right after the extras' pixel row");

	const org::services::CommitUploadHooks& Draws::CommitHooks()
	{
		static const org::services::CommitUploadHooks hooks{ .onError = ::RenderGraph::FatalHandler("Drawcall Limit Fix") };
		return hooks;
	}

	std::shared_ptr<org::runtime::StagedUploadBatch> Draws::AcquireCommitBatch(std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>>& a_pool)
	{
		DCLF_ZONE("CS.DCLF.Stage.AcquireBatch");
		return org::services::AcquireStagedBatch(a_pool, std::size_t{ 1 } << 20);
	}

	std::shared_ptr<const StreamViews> Draws::MakeStreamViews(ObjectRecordStore& a_objects, ExtrasStore& a_extras, GeometryStore& a_geometries, const TablesContentEpochs& a_oldest,
		std::shared_ptr<const SceneTables> a_tables, std::uint32_t a_generation, std::uint32_t a_frame)
	{
		DCLF_ZONE("CS.DCLF.MakeStreamViews");
		auto views = std::make_shared<StreamViews>();
		const SceneTables& tables = *a_tables;
		views->tables = std::move(a_tables);
		views->generation = a_generation;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.MakeStreamViews.Stores", 3, 1, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.MakeStreamViews.StoresShards");
			for (std::size_t s = a_begin; s < a_end; ++s) {
				if (s == 0)
					UpdateObjectRecords(a_objects, a_oldest.objects, tables, a_generation, a_frame, views->objects);
				else if (s == 1)
					UpdateExtras(a_extras, a_oldest.extras, tables, a_generation, views->extras);
				else
					UpdateGeometryDraws(a_geometries, a_oldest.geometries, tables, a_generation, a_frame, views->geometries);
			}
		});
		return views;
	}

	namespace
	{
		// Render thread. Regions holding the snapshot's bucket tables and the revision's class tables.
		Draws::LatchRegionsHeld mainBucketRegions;
		Draws::LatchRegionsHeld mainClassRegions;
	}

	// What CommitMainPayload's stages share.
	struct Draws::MainCommit
	{
		const Capture& capture;
		const FrameBlocks& blocks;
		const MainPayload& payload;
		const std::shared_ptr<Resources>& resources;
		IndirectDraws::Stats& stats;
		std::vector<std::shared_ptr<const void>>& bindingOwners;
		const PayloadVersions& parts;
		const NamedVersions& adopted;
		CommitUploads& uploads;
		LatchedUploads& latched;
		const std::shared_ptr<const PassFrame>& shape;
		const org::RunRef& run;
		std::uint32_t frameNumber;
		bool depthOnly;
	};

	namespace
	{
		/** @brief Hands phase 1 the camera that drew the pyramid. A frame without a build leaves the next one no camera. */
		void LatchPreviousCamera(const Draws::MainCommit& a_commit, BuildDrawsLatch& a_latch)
		{
			auto* pyramid = a_commit.resources->hzbPyramid.get();
			if (!pyramid)
				return;
			auto& history = pyramid->history;
			if (history.valid) {
				GpuPyramidCamera record{};
				std::memcpy(record.viewProj, history.viewProj.data(), sizeof(record.viewProj));
				std::memcpy(record.eye, history.eye.data(), sizeof(record.eye));
				const auto& latchBlock = *a_commit.shape->latch;
				const std::uint32_t offset = a_commit.shape->latchLayout.PreviousCameraOffset();
				latchBlock.WriteValue(a_commit.run, offset, record);
				a_latch.pyramidCameraOffset = static_cast<std::uint32_t>(latchBlock.Offset(a_commit.run)) + offset;
			}
			std::memcpy(history.viewProj.data(), a_latch.viewProj, sizeof(a_latch.viewProj));
			history.eye = { a_latch.cullEye[0], a_latch.cullEye[1], a_latch.cullEye[2] };
			history.valid = (a_latch.cullFlags & 0xFu) >= 2;
		}

		/** @brief Fatal in development builds. Release counts a defect, logs the first and draws on. */
		void NoteDrawInputs(std::string_view a_what)
		{
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count, a_what);
		}

		// Unresolved frame textures (FrameTextureAt) read zero, like an unbound view.
		void CountMissingFrameTextures(const MainCommit& a_commit, const std::array<std::uint32_t, kTextureRegisters>& a_frameTextures)
		{
			DCLF_ZONE("CS.DCLF.CMP.CountMissingFrameTextures");
			std::uint32_t frameTexturesMissing = 0;
			std::array<std::uint64_t, 2> missingRegisters{};
			for (std::uint32_t t = kPixelTextureSlots; t < kTextureRegisters; ++t) {
				if (!((a_commit.payload.frameRegisters[t / 64] >> (t % 64)) & 1) || a_frameTextures[t] != kInvalidIndex)
					continue;
				++frameTexturesMissing;
				missingRegisters[t / 64] |= 1ull << (t % 64);
				NoteDrawInputs(fmt::format("frame texture t{} is read but not resolved", t));
			}
			a_commit.stats.frameTexturesMissing = frameTexturesMissing;
			a_commit.stats.frameTexturesMissingRegisters = missingRegisters;
		}

		// Every register a draw's rows do not give.
		void WriteFrameRecord(const MainCommit& a_commit, const std::array<std::uint32_t, kTextureRegisters>& a_frameTextures)
		{
			DCLF_ZONE("CS.DCLF.CMP.WriteFrameRecord");
			const auto& resources = *a_commit.resources;
			const auto& values = FrameValues::Get();
			const DrawBindings frameRecord = FrameRecordOf(resources.frameConstantsAddress, resources.frameConstantsRef, *resources.frameBlocks, a_commit.blocks.vsMask,
				a_commit.blocks.psMask, a_frameTextures, a_commit.parts, { values.PlacementsIndex(), values.PalettesIndex(), values.ShadingIndex() }, a_commit.adopted,
				*resources.scene, a_commit.frameNumber);
			a_commit.latched(resources.frameConstants, &frameRecord, sizeof(frameRecord), std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes);
			if (resources.frameBlocks->textures)
				resources.frameBlocks->textures->Write(a_commit.run, frameRecord.textures);
		}

		void LatchFrameSlots(const MainCommit& a_commit)
		{
			DCLF_ZONE("CS.DCLF.CMP.LatchFrameSlots");
			const auto& resources = a_commit.resources;
			const auto& blocks = a_commit.blocks;
			auto& latched = a_commit.latched;
			auto& uploads = a_commit.uploads;
			// Every draw's b3.
			for (std::uint32_t slot = 0; slot < kConstantBufferRegisters; ++slot) {
				if (!blocks.vs[slot].empty())
					latched(resources->frameConstants, blocks.vs[slot].data(), blocks.vs[slot].size(), FrameSlotOffset(false, slot));
				if (!blocks.ps[slot].empty())
					latched(resources->frameConstants, blocks.ps[slot].data(), blocks.ps[slot].size(), FrameSlotOffset(true, slot));
			}
			ZeroSharedLightOnce(uploads, resources->frameConstants, resources->sharedLightZeroed);
			LatchFrameRows(latched, resources->frameConstants);
		}

		void CopyBuildStats(const MainCommit& a_commit)
		{
			const auto& payload = a_commit.payload;
			auto& stats = a_commit.stats;
			stats.residentInputs = static_cast<std::uint32_t>(payload.resident.Count());
			stats.records = static_cast<std::uint32_t>(payload.materialRows.Count());
			auto& lastEpoch = stats.residentLastEpoch[a_commit.depthOnly ? 0 : 1];
			stats.residentEpochs += payload.resident.ContentEpoch() != lastEpoch ? 1 : 0;
			lastEpoch = payload.resident.ContentEpoch();
			if (a_commit.depthOnly)
				return;
			stats.residentDraws = payload.residentDraws;
			stats.residentUndrawable = payload.residentUndrawable;
			stats.decalsDrawn = payload.decalsDrawn;
			stats.residentResyncs += payload.residentResyncs;
			for (std::size_t k = 0; k < stats.residentResyncBy.size(); ++k)
				stats.residentResyncBy[k] += (payload.residentResyncReasons >> k) & 1u;
			stats.residentDecalRetakes += payload.residentDecalRetakes;
		}

		/**
		 * @brief Colour's EQUAL test needs both epochs to rasterise identically. A colour epoch with another depth range than its Z-prepass draws no
		 * opaque colour, so the target's clear shows where DCLF's objects are.
		 */
		void CheckDepthRange(const PassFrame& a_shape, bool a_depthOnly, std::uint32_t a_frame)
		{
			static std::uint64_t prepassFrame = ~0ull;
			static std::array<float, 2> prepass{};
			static std::uint32_t differs = 0;
			const std::array range{ a_shape.minDepth, a_shape.maxDepth };
			if (a_depthOnly) {
				prepassFrame = a_frame;
				prepass = range;
			} else if (prepassFrame == a_frame && prepass != range && differs++ < 8) {
				logger::warn("[DCLF] frame {}: the colour epoch's depth range [{}, {}] is not the Z-prepass's [{}, {}]; its EQUAL test draws nothing", a_frame, range[0], range[1],
					prepass[0], prepass[1]);
			}
		}

		/** @brief The revision sized the sequences for the scene's draw bound. */
		void CheckMainDraws(const MainCommit& a_commit)
		{
			const auto& payload = a_commit.payload;
			const auto& shape = *a_commit.shape;
			if (payload.residentDraws > shape.sequenceDraws)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} draws past the sequence buffer's {} (the scene's draw bound missed them)", payload.residentDraws, shape.sequenceDraws));
			for (std::uint32_t group = 0; group < kDecalGroups && !a_commit.depthOnly; ++group)
				if (payload.decalCount[group] > shape.sequenceDecals)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} decals past the sequence buffer's {} per group", payload.decalCount[group], shape.sequenceDecals));
			CheckDepthRange(shape, a_commit.depthOnly, a_commit.frameNumber);
			a_commit.stats.drawn = payload.residentDraws;
		}

		void FillCullLatch(const MainCommit& a_commit, BuildDrawsLatch& a_latch)
		{
			const auto& resources = a_commit.resources;
			const auto& shape = *a_commit.shape;
			const bool depthOnly = a_commit.depthOnly;
			const std::uint32_t frameNumber = a_commit.frameNumber;
			a_latch.placementsIndex = FrameValues::Get().PlacementsIndex();
			a_latch.fadeSeedsIndex = CullBindingIndex(Api::CullBindingSlot::RootSeeds, *resources->scene, frameNumber, a_commit.adopted);
			// The commit hooks have published this frame's portal programs.
			a_latch.portalProgramsIndex = depthOnly ? CullBindingIndex(Api::CullBindingSlot::Programs, *resources->scene, frameNumber, a_commit.adopted) : 0u;
			a_latch.fadeRootBoundsIndex = depthOnly ? CullBindingIndex(Api::CullBindingSlot::RootBounds, *resources->scene, frameNumber, a_commit.adopted) : 0u;
			// Index 0 gates nothing.
			if (!depthOnly)
				a_latch.strictGatesIndex = CullBindingIndex(Api::CullBindingSlot::StrictGates, *resources->scene, frameNumber, a_commit.adopted);
			PayloadLatch(a_commit.parts, a_latch);
			// Cull-only candidates included.
			a_latch.drawCount = static_cast<std::uint32_t>(a_commit.payload.resident.Count());
			a_latch.dispatch[0] = Draws::InputGroups(a_latch.drawCount);
			a_latch.dispatch[1] = 1;
			a_latch.dispatch[2] = 1;
			a_latch.cullFlags = std::to_underlying(ConfiguredCull());
			// Depth culls every candidate. Colour draws the members and writes every decal slot.
			a_latch.viewBits = depthOnly ? kDepthViewBits : kColourViewBits;
			a_latch.visibilityStamp = frameNumber & kFrustumStampMask;  // BuildDrawsCS keeps flags in the top bits
			// "In view last frame" is the last render that stamped.
			if (depthOnly)
				a_latch.previousVisibilityStamp = Direct::MainStampBefore(frameNumber);
			if (resources->hzb && shape.width && shape.height) {
				// Mip 0 covers twice its size in source pixels, so image UVs scale by the rendered share.
				const auto scale = [](std::uint32_t a_rendered, std::uint32_t a_covered) {
					const double ratio = a_covered ? std::min(1.0, double(a_rendered) / double(a_covered)) : 0.0;
					return static_cast<std::uint32_t>(std::lround(ratio * 65535.0)) & 0xFFFFu;
				};
				a_latch.hzbUvScalePacked = scale(shape.width, resources->hzbWidth * 2) | (scale(shape.height, resources->hzbHeight * 2) << 16);
			}
			// The culling must use the draws' ViewProj, unjittered.
			std::array<float, 16> viewProj;
			std::memcpy(viewProj.data(), &Snapshot::FrameCamera::Main().data.CameraViewProjUnjittered, sizeof(viewProj));
			LatchCullCamera(a_latch, viewProj, a_commit.capture.eye);
			LatchMapHide(a_latch);
			if (depthOnly) {
				// Captured at frame start (Features/Fades).
				Api::LatchRootGlobals(a_latch.fadeEye, a_latch.treeHeight);
				// For terrain twin buckets. Zero without a test.
				(void)Api::NearTwinTest(a_latch.terrainNear);
			}
			// Both segments read LOD skin levels from them.
			a_latch.fadeStatesIndex = CullBindingIndex(Api::CullBindingSlot::RootStates, *resources->scene, frameNumber, a_commit.adopted);
		}
	}

	// Clamped to the latch size the producer reserved.
	void IndirectDraws::Impl::CommitShadowInputs(bool a_depthOnly, const PassFrame& a_shape, std::uint32_t a_revisionEpoch)
	{
		if (!a_depthOnly) {
			// Needed every frame, whether or not the entry exclusion ran.
			sunCascades.clear();
			Api::SunCascadeSink cascadeSink(sunCascades);
			Api::SampleSunCascades(cascadeSink);
			// Without cascades sun-lit passes draw unshadowed, which is only right in interiors.
			const auto& snapshot = Snapshot::Current();
			sunTestEmpty += sunCascades.empty() && !(snapshot && snapshot->interior) ? 1 : 0;
			const std::uint32_t sunTestFrames = sunTestWindow.count + 1;
			if (sunTestWindow.Tick()) {
				logger::info("[DCLF] colour sun test: {} of {} frames without the sun's cascades{}", sunTestEmpty, sunTestFrames, sunTestEmpty ? " <- NO CASCADES" : " <- OK");
				sunTestEmpty = 0;
			}
			shadowVolumes.clear();
			Api::SampleLightVolumes(shadowVolumes);
		}
		if (sunCascades.size() > a_shape.latchLayout.cascades || shadowVolumes.size() > a_shape.latchLayout.shadowVolumes) {
			++revisions.latchClamped[a_revisionEpoch];
			sunCascades.resize(std::min<std::size_t>(sunCascades.size(), a_shape.latchLayout.cascades));
			shadowVolumes.resize(std::min<std::size_t>(shadowVolumes.size(), a_shape.latchLayout.shadowVolumes));
		}
	}

	// From t16 up, into the frame record.
	void IndirectDraws::Impl::ResolveFrameTextures(const MainCommit& a_commit, std::array<std::uint32_t, kTextureRegisters>& a_frameTextures)
	{
		DCLF_ZONE("CS.DCLF.CMP.ResolveFrameTextures");
		a_frameTextures.fill(kInvalidIndex);
		const auto frameTextures = Extensions::RegisteredFrameTextures();
		if (a_commit.depthOnly) {
			for (const auto& texture : frameTextures)
				if (std::uint32_t graphIndex = 0; texture.depth && Extensions::FrameTextureIndex(texture, graphIndex))
					a_frameTextures[texture.textureRegister] = graphIndex;
			return;
		}
		const auto frameTextureAt = Extensions::FrameTextureIndices();
		// The graph buffers the colour passes declare.
		const auto& frameBuffers = a_commit.resources->frameBuffers;
		std::array<bool, kTextureRegisters> copied{};
		for (const auto& frameBuffer : frameBuffers)
			if (frameBuffer.textureRegister < kTextureRegisters)
				copied[frameBuffer.textureRegister] = true;
		DCLF_ZONE_NAMED(registersZone, "CS.DCLF.CMP.FT.Registers", true);
		for (std::uint32_t t = kPixelTextureSlots; t < kTextureRegisters; ++t) {
			const auto at = frameTextureAt[t];
			const auto* const texture = at != Extensions::kNoFrameTexture ? &frameTextures[at] : nullptr;
			// A register nobody registers has no source.
			if (((a_commit.payload.frameRegisters[t / 64] >> (t % 64)) & 1) && !Extensions::FrameRegisterProvided(t))
				Extensions::UnprovidedFrameRegister("a main-view program", t);
			if (!copied[t])
				a_frameTextures[t] = FrameTextureAt(texture, t, false);
		}
		ZoneNamedN(frameBuffersZone, "CS.DCLF.CMP.FT.FrameBuffers", true);
		for (const auto& frameBuffer : frameBuffers) {
			LatchFrameBuffer(a_commit.latched, frameBuffer);
			a_frameTextures[frameBuffer.textureRegister] = frameBuffer.copy->GetSRVInfo(0).slot.index;
		}
	}

	// Before every pass of this epoch.
	void IndirectDraws::Impl::UploadSceneStreams(const MainCommit& a_commit)
	{
		DCLF_ZONE("CS.DCLF.CMP.SceneStreamsAndHooks");
		const auto& adopted = a_commit.adopted;
		const auto& epochResources = a_commit.resources;
		const bool depthOnly = a_commit.depthOnly;
		Api::UploadVertexStream(adopted, a_commit.payload.streamRows, *epochResources->scene, a_commit.uploads);
		Extensions::RunCommitHooks({ depthOnly ? Api::CommitKind::Depth : Api::CommitKind::Colour, adopted, Scene::FrameView::Get().GetTables(),
			Scene::FrameView::Get().SceneStep(), *epochResources->scene, a_commit.uploads, &a_commit.latched, a_commit.bindingOwners, nullptr, a_commit.parts[Draws::PayloadPart::MaterialRows].ref, adoptedSnapshot->publication->lookups,
			a_commit.payload.streamRows });
	}

	void IndirectDraws::Impl::ZeroCommitCounts(const MainCommit& a_commit)
	{
		const auto& epochResources = a_commit.resources;
		auto& latched = a_commit.latched;
		auto& uploads = a_commit.uploads;
		const bool depthOnly = a_commit.depthOnly;
		// Colour clears only its own words, or it would erase the depth phases' counters before they are read.
		const std::size_t zeroBytes = depthOnly ? sizeof(kZeroCounts) : kColourCountWords * sizeof(std::uint32_t);
		latched(epochResources->count, kZeroCounts, zeroBytes, 0);
		// Until phase 1 appends to the retest list, phase 2 dispatches nothing.
		if (depthOnly && epochResources->retestDispatch)
			latched(epochResources->retestDispatch, kRetestDispatchReset, sizeof(kRetestDispatchReset), 0);
		// Zeroed once. The downsample resets it afterwards.
		if (depthOnly && epochResources->hzbScratch && !epochResources->hzbScratchZeroed) {
			static constexpr std::uint32_t kZero = 0;
			uploads(epochResources->hzbScratch, &kZero, sizeof(kZero), 0);
			epochResources->hzbScratchZeroed = true;
		}
		if (!depthOnly) {
			if (const auto words = a_commit.shape->plainPlan->Words(); words && epochResources->plainCounts) {
				plainCountZeros.assign(words, 0u);
				latched(epochResources->plainCounts, plainCountZeros.data(), std::size_t(words) * sizeof(std::uint32_t), 0);
			}
		}
	}

	// Returns the index pool's copies. A slot without a published pipeline maps to none, and BuildDraws drops its draws.
	std::uint32_t IndirectDraws::Impl::WriteDepthBuckets(const MainCommit& a_commit, BuildDrawsLatch& a_latch)
	{
		const auto& epochResources = a_commit.resources;
		const auto& writePlan = *a_commit.shape->zPlan;
		const auto& latchBlock = *a_commit.shape->latch;
		const auto& layout = a_commit.shape->latchLayout;
		const std::uint32_t poolCopies = UpdateIndexPool(a_commit.adopted, *epochResources->pool, Scene::FrameView::Get().GetTables(),
			Scene::FrameView::Get().GetTablesGeneration(), latchBlock, a_commit.run, layout.PoolOffset(), a_commit.uploads);
		// Slots added since the plan map to none.
		const auto planned = static_cast<std::uint32_t>(writePlan.map.size());
		const auto slots = std::min(std::max(planned, InstalledPipelineSlots()), layout.buckets);
		const std::uint32_t buckets = writePlan.Buckets();
		// The snapshot's, so only written when this region holds another snapshot's.
		auto& held = mainBucketRegions.Of(a_commit.run, a_commit.shape->latch, a_commit.shape, slots);
		if (!Draws::LatchRegionsHeld::Hold(held, 0)) {
			WriteBucketMap(latchBlock, a_commit.run, layout.BucketMapOffset(), writePlan.map, slots);
			if (buckets) {
				const std::size_t words = std::size_t(buckets) * 2;
				latchBlock.Write(a_commit.run, layout.BucketTableOffset(), std::as_bytes(std::span(writePlan.table.data(), words)));
				latchBlock.Write(a_commit.run, layout.PhaseTwoBucketTableOffset(), std::as_bytes(std::span(writePlan.table.data() + words, words)));
			}
		}
		if (buckets) {
			zBucketZeros.assign(buckets, 0u);
			for (const auto& counts : epochResources->zBucketCounts)
				a_commit.latched(counts, zBucketZeros.data(), std::size_t(buckets) * sizeof(std::uint32_t), 0);
		}
		const auto region = static_cast<std::uint32_t>(latchBlock.Offset(a_commit.run));
		a_latch.bucketTableOffset = region + layout.BucketTableOffset();
		a_latch.phaseTwoBucketTableOffset = region + layout.PhaseTwoBucketTableOffset();
		a_latch.bucketMapOffset = region + layout.BucketMapOffset();
		return poolCopies;
	}

	void IndirectDraws::Impl::WriteShadowLatch(const MainCommit& a_commit, BuildDrawsLatch& a_latch)
	{
		const auto& latchBlock = *a_commit.shape->latch;
		const auto& layout = a_commit.shape->latchLayout;
		// A region's count, then its rows. Returns its offset in the latch block.
		const auto write = [&](std::uint32_t a_offset, const auto& a_rows) {
			const std::uint32_t header[4] = { static_cast<std::uint32_t>(a_rows.size()), 0, 0, 0 };
			latchBlock.Write(a_commit.run, a_offset, std::as_bytes(std::span(header)));
			if (!a_rows.empty())
				latchBlock.Write(a_commit.run, a_offset + kSunRegionHeader, std::as_bytes(std::span(a_rows)));
			return static_cast<std::uint32_t>(latchBlock.Offset(a_commit.run)) + a_offset;
		};
		a_latch.sunState = kSunTestOn;
		a_latch.sunCascadeOffset = write(MainLatchLayout::CascadeOffset(), sunCascades);
		a_latch.localShadowOffset = write(layout.ShadowVolumeOffset(), shadowVolumes);
		const auto conditions = AttachedGraphConditions();
		const auto& foliage = a_commit.resources->scene->foliage;
		CountReadback::Words words;
		CountReadback::Committed counts;
		if (conditions.cpuPipeline) {
			a_commit.resources->countReadback->Drop();
			a_commit.stats.counts = {};
		} else {
			counts = a_commit.resources->countReadback->Commit(a_commit.run,
				{ .stamp = a_latch.visibilityStamp, .foliage = foliage && !conditions.interior, .inputs = a_latch.drawCount, .renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0 }, words);
		}
		if (counts.read)
			a_commit.stats.NoteCounts(words);
		if (foliage && counts.read && counts.last.foliage)
			foliage->demand->Note(words[kCountFoliagePoseGroupsWord]);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::CullLatchWritten{ a_latch, counts.last, counts.read ? &words : nullptr });
	}

	// The bucket map that routes every colour draw.
	void IndirectDraws::Impl::WriteClassRegion(const MainCommit& a_commit, BuildDrawsLatch& a_latch)
	{
		const auto& latchBlock = *a_commit.shape->latch;
		const auto& layout = a_commit.shape->latchLayout;
		const auto& map = a_commit.shape->plainPlan->map;
		if (map.size() > kPlainMapHeaderWords + layout.plainMapWords)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} bucket map words past the culling latch's {}", map.size(), kPlainMapHeaderWords + layout.plainMapWords));
		auto& held = mainClassRegions.Of(a_commit.run, a_commit.shape->latch, a_commit.shape, 0);
		if (!Draws::LatchRegionsHeld::Hold(held, 0))
			latchBlock.Write(a_commit.run, layout.PlainMapOffset(), std::as_bytes(std::span(map)));
		a_latch.plainMapOffset = static_cast<std::uint32_t>(latchBlock.Offset(a_commit.run)) + layout.PlainMapOffset();
	}

	void IndirectDraws::Impl::CommitMainPayload(const Capture& a_capture, const FrameBlocks& a_blocks, bool a_depthOnly, const MainPayload& a_payload,
		const std::shared_ptr<Resources>& a_resources, IndirectDraws::Stats& a_stats,
		std::vector<std::shared_ptr<const void>>& a_bindingOwners, const EpochRevision& a_revision)
	{
		DCLF_ZONE("CS.DCLF.CommitMainPayload");
		// Until this execution retires.
		for (auto& owner : Scene::FrameView::Get().TakeRetiredImports())
			a_bindingOwners.push_back(std::move(owner));
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		const auto& adopted = Adopted();
		CommitUploads uploads(commitStagedPool, adopted, &a_resources->scene->content);
		const auto revisionEpoch = EpochOfShape(ShapeKind::Main, static_cast<std::uint32_t>(a_depthOnly ? kDepthShape : kColourShape));
		const auto& shape = a_revision.shape.main;
		CommitShadowInputs(a_depthOnly, *shape, revisionEpoch);
		const org::RunRef run = org::host::CurrentRun(*RenderGraphRuntime::Get().Host());
		// The epoch's first pass copies the latch.
		auto latched = LatchedUploads(shape->latched, uploads, run);
		const MainCommit commit{ a_capture, a_blocks, a_payload, a_resources, a_stats, a_bindingOwners, *InstalledPayload(), adopted, uploads, latched, shape, run,
			frameNumber, a_depthOnly };
		{
			DCLF_ZONE("CS.DCLF.CMP.FrameTextures");
			std::array<std::uint32_t, kTextureRegisters> frameTextures;
			ResolveFrameTextures(commit, frameTextures);
			// The prepass's programs read only what ResolveFrameTextures gives a depth commit.
			if (!a_depthOnly)
				CountMissingFrameTextures(commit, frameTextures);
			WriteFrameRecord(commit, frameTextures);
		}
		LatchFrameSlots(commit);
		UploadSceneStreams(commit);
		{
			DCLF_ZONE("CS.DCLF.CMP.CountsAndStats");
			// After the commit hooks, since the visibility readback reads the root states the depth epoch steps.
			if (a_depthOnly)
				ArmVisibilityReadback(*a_resources->scene, uploads);
			ZeroCommitCounts(commit);
			CopyBuildStats(commit);
		}
		BuildDrawsLatch latch{};
		std::uint32_t poolCopies = 0;
		{
			DCLF_ZONE("CS.DCLF.CMP.CullLatch");
			CheckMainDraws(commit);
			FillCullLatch(commit, latch);
			if (a_depthOnly) {
				if (a_resources->pool)
					poolCopies = WriteDepthBuckets(commit, latch);
				LatchPreviousCamera(commit, latch);
				// For a view that draws this frame's depth commit.
				a_resources->depthCommitted = { frameNumber, latch.drawCount, adopted.Serial() };
			} else {
				WriteShadowLatch(commit, latch);
				WriteClassRegion(commit, latch);
			}
			shape->latch->WriteValue(run, 0, latch);
		}
		{
			DCLF_ZONE("CS.DCLF.CMP.LatchedFinish");
			(void)latched.Finish();
		}
		// Reflection faces, first person depth. Their latches and owners join this execution.
		std::uint32_t hostedDrawn = 0;
		if (const auto hosts = EpochTraitsOf(revisionEpoch).hostsMask; hosts && hostedWork && *hostedWork) {
			hostedCommit = { revisionEpoch, &a_bindingOwners, 0 };
			(*hostedWork)();
			hostedDrawn = std::exchange(hostedCommit, {}).drawn & hosts;
		}
		const Direct::MainCommitInputs site{ shape, a_resources, &adopted, &latch, sunCascades, shadowVolumes };
		if (a_depthOnly)
			Direct::DepthCommitted(site);
		else
			Direct::ColourCommitted(site);
		// The CPU pipeline's site draws from this commit, and its graph may have no recording.
		if (!Draws::CpuFrame() || (a_revision.recordings && !a_revision.recordings->recordings.empty())) {
			const auto& recordings = *a_revision.recordings;
			// Variant 1 skips the index pool's dispatch, for a commit that gave out no range.
			const std::size_t variant = a_depthOnly && !poolCopies && recordings.Variants() > 1 ? 1 : 0;
			// When no shadow epoch did this frame.
			if (a_depthOnly)
				FrameValues::Get().LatchScatter(run);
			SubmitRevisionRecording(revisionEpoch, recordings, recordings.IndexOf(variant, hostedDrawn));
		}
	}
}
