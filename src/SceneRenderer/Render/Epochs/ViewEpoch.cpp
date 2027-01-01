// The view epochs on the render thread. Their passes are in ViewEpochRecord.cpp, and their captures belong to the view features.

#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/Gpu/NamedRefs.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Resources/FrameRecords.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <ORGModuleServices/Passes/BucketPlan.h>
#include <OpenRenderGraph/Host/HostAccess.h>

#include <algorithm>

namespace SceneRenderer
{
	namespace Draws
	{
		const ViewTraits& TraitsOf(ViewKind a_kind)
		{
			// First read after InstallFeatures.
			static const auto kTraits = [] {
				std::array<ViewTraits, kViews> traits{};
				for (const auto& slot : ViewSlots())
					traits[ViewIndex(slot.view)] = { Extensions::ViewEntryOf(slot.view).shape, slot.view };
				return traits;
			}();
			return kTraits[ViewIndex(a_kind)];
		}

		bool HasViewStage(const ViewTraits& a_traits, std::string_view a_key)
		{
			return std::ranges::contains(Api::ViewStages(a_traits.targets), a_key);
		}

		bool ViewForwardKey(ViewKind a_kind, const SceneTables& a_tables, std::size_t a_slot, std::uint64_t a_leftOut, ForwardPipelineKey& a_key)
		{
			if (a_slot >= a_tables.pipelines.size() || !a_tables.PipelineUsed(a_slot))
				return false;
			const auto& pipelineKey = a_tables.pipelines[a_slot];
			if ((a_leftOut >> ((pipelineKey.passDescriptor >> 24) & 0x3f)) & 1)
				return false;
			const std::uint32_t raster = ((pipelineKey.rasterFlags & kRasterTwoSided) ? ForwardPipelineKey::kForwardTwoSided : 0u) |
			                             (RasterLines(pipelineKey.rasterFlags) ? ForwardPipelineKey::kForwardLines : 0u);
			// Without Deferred, since view sets draw forward. The set's rule decides whether and with what it draws the slot.
			const auto& entry = Extensions::ViewEntryOf(a_kind);
			Api::ViewSetPipeline pipeline{ pipelineKey.vertexDescriptor, pipelineKey.pixelDescriptor & ~kLightingPixelDeferred };
			if (entry.pipelines && !entry.pipelines(pipelineKey, pipeline))
				return false;
			a_key = ForwardPipelineKey{ pipeline.vertexDescriptor, pipeline.pixelDescriptor, entry.keys.keyFlags | raster, pipelineKey.runtimeVertex,
				pipelineKey.runtimePixel };
			return true;
		}

		void ViewPipelinesOf(ViewKind a_kind, const PipelineCatalog* a_catalog, const SceneTables& a_tables, const ForwardTargets& a_targets, bool a_on,
			std::uint64_t a_leftOut, std::vector<rhi::PipelineHandle>& a_slots)
		{
			a_slots.assign(a_on ? a_tables.pipelines.size() : 0, rhi::PipelineHandle{});
			for (std::size_t p = 0; p < a_slots.size(); ++p)
				if (ForwardPipelineKey key; ViewForwardKey(a_kind, a_tables, p, a_leftOut, key))
					a_slots[p] = ForwardPipelineOf(a_catalog, key, a_targets);
		}

		void ViewForwardSlotsOf(const SceneTables& a_tables, bool a_on, std::vector<std::uint8_t>& a_slots)
		{
			a_slots.assign(a_on ? a_tables.pipelines.size() : 0, 0);
			for (std::size_t p = 0; p < a_slots.size(); ++p)
				a_slots[p] = a_tables.PipelineUsed(p) && RasterForward(a_tables.pipelines[p].rasterFlags) && !RasterRefraction(a_tables.pipelines[p].rasterFlags) ? 1 : 0;
		}

		namespace
		{
			// Render thread. The latch regions already holding the shape's maps and face tables.
			std::array<Draws::LatchRegionsHeld, Api::kMaxViewSets> viewShapeRegions;

			/** @brief Lookups::kNone, which is past every table by set index, for a slot without one. */
			std::uint32_t SetIndexOf(const Lookups& a_lookups, std::uint32_t a_slot)
			{
				return a_slot < a_lookups.pipelines.size() ? a_lookups.pipelines[a_slot].setIndex : Lookups::kNone;
			}
		}

		void PlanViewBuckets(const ViewTraits& a_traits, const MainLayout& a_main, const Lookups& a_lookups, const IndirectState& a_indirect,
			std::span<const rhi::PipelineHandle> a_slotPipelines, std::span<const std::uint8_t> a_forwardSlots, ViewPlan& a_out)
		{
			const auto slots = static_cast<std::uint32_t>(a_main.zBucketCapacity.size());
			a_out.map.assign(slots, kNoBucket);
			a_out.buckets.clear();
			// Slots whose depth and colour pipelines match share a bucket.
			org::services::BucketGrouping<std::pair<rhi::PipelineHandle, rhi::PipelineHandle>> grouping;
			for (std::uint32_t p = 0; p < slots; ++p) {
				if (p >= a_slotPipelines.size() || !a_slotPipelines[p].valid() || !a_main.zBucketCapacity[p])
					continue;
				rhi::PipelineHandle depth{};
				if (a_traits.OverMainView()) {
					// As PlanZBuckets takes it.
					const std::uint32_t set = SetIndexOf(a_lookups, p);
					const std::uint32_t group = set < a_indirect.zGroups.size() ? a_indirect.zGroups[set] : kNoBucket;
					if (group >= a_indirect.zPipelines.size() || !a_indirect.zPipelines[group].valid())
						continue;
					depth = a_indirect.zPipelines[group];
				}
				const auto colour = a_slotPipelines[p];
				const std::uint32_t bucket = grouping.Add({ depth, colour });
				if (bucket == a_out.buckets.size())
					a_out.buckets.push_back(ViewFrame::Bucket{ depth, colour, 0, 0 });
				a_out.buckets[bucket].capacity += a_main.zBucketCapacity[p];
				a_out.map[p] = bucket;
			}
			a_out.draws = org::services::LayOutBuckets(std::span(a_out.buckets));
			a_out.forward = false;
			for (std::uint32_t p = 0; p < slots && p < a_forwardSlots.size() && !a_out.forward; ++p) {
				const std::uint32_t set = SetIndexOf(a_lookups, p);
				a_out.forward = a_forwardSlots[p] && a_out.map[p] == kNoBucket && p < a_main.slotCapacity.size() && a_main.slotCapacity[p] &&
				                set < a_indirect.plainColour.size() && a_indirect.plainColour[set].valid();
			}
		}

		std::shared_ptr<ViewFrame> MakeViewShape(const ViewResources& a_resources, const ViewShapeInputs& a_in)
		{
			const auto& traits = *a_resources.traits;
			const auto& latches = *a_in.latches;
			auto frame = std::make_shared<ViewFrame>();
			frame->kind = traits.kind;
			frame->resourceHeap = a_in.resourceHeap;
			frame->samplerHeap = a_in.samplerHeap;
			frame->indirect = a_in.indirect;
			frame->latch = latches.latch;
			frame->width = a_in.width;
			frame->height = a_in.height;
			frame->depthRange = a_in.depthRange;
			frame->sequenceDraws = a_in.sequenceDraws;
			frame->buckets = a_in.plan.buckets;
			frame->forward = a_in.plan.forward;
			frame->latchLayout = latches.layout;
			frame->map = std::make_shared<const std::vector<std::uint32_t>>(a_in.plan.map);
			// A cull thread per word of its lists' units.
			for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
				const auto& in = a_in.faces[d];
				if (!in.pipeline.valid())
					continue;
				const auto& faces = Extensions::DrawFamilies()[d].faces;
				frame->faces[d].pipeline = in.pipeline;
				frame->faces[d].signature = in.signature;
				frame->faces[d].groups = static_cast<std::uint32_t>((std::uint64_t(in.units) * faces.unitWords + faces.cullGroup - 1) / faces.cullGroup);
			}
			// The view's frame record gives its blocks, with VS and PS b12 the face's camera.
			const auto base = FramePushWords(a_in.frameConstantsAddress, a_in.frameConstantsRef, a_in.frameBlocks ? a_in.frameBlocks->TableBase(0) : 0u);
			frame->push.assign(traits.faces, base);
			frame->frameTextures = a_in.frameBlocks ? a_in.frameBlocks->textures : nullptr;
			// A view with its own frame constants holds a record and a block table per face.
			const bool faceRecords = a_resources.frameConstants && a_resources.frameBlocks && a_resources.frameBlocks->faces > 1;
			for (std::uint32_t f = 1; faceRecords && f < traits.faces; ++f) {
				auto& words = frame->push[f];
				const std::uint64_t record = (std::uint64_t(words[kFramePushRecord + 1]) << 32 | words[kFramePushRecord]) + std::uint64_t(f) * sizeof(DrawBindings);
				words[kFramePushRecord] = static_cast<std::uint32_t>(record);
				words[kFramePushRecord + 1] = static_cast<std::uint32_t>(record >> 32);
				words[kFramePushRecordRef + 1] += f * static_cast<std::uint32_t>(sizeof(DrawBindings));
				words[kFramePushBlocks] = a_resources.frameBlocks->TableBase(f);
			}
			// Each face's block and family rows from the latch, with the counters zeroed.
			auto& fromLatch = frame->latched[0];
			auto& fromZeros = frame->latched[1];
			fromLatch.latch = latches.latch;
			fromZeros.latch = latches.zeros;
			fromZeros.fixed = true;
			fromZeros.copies.push_back({ a_resources.count.get(), 0, static_cast<std::uint32_t>(sizeof(kZeroCounts)), 0 });
			const auto bucketBytes = static_cast<std::uint32_t>(std::max<std::size_t>(frame->buckets.size(), 1) * sizeof(std::uint32_t));
			for (std::uint32_t f = 0; f < traits.faces; ++f) {
				const std::uint32_t face = latches.layout.FaceOffset(f);
				fromZeros.copies.push_back({ a_resources.bucketCounts->Key(), 0, bucketBytes, std::uint64_t(f) * latches.layout.buckets * 4 });
				fromLatch.copies.push_back({ a_resources.blocks.get(), face, kViewBlockBytes, std::uint64_t(f) * kViewBlockBytes });
				for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
					if (frame->faces[d].pipeline.valid() && a_resources.faceRows[d][f] && a_resources.faceLists[d][f]) {
						const auto& faces = Extensions::DrawFamilies()[d].faces;
						const auto& place = Extensions::DrawFamilyFacePlace(d);
						fromLatch.copies.push_back({ a_resources.faceRows[d][f].get(), face + place.rowInFace, faces.rowBytes, 0 });
						fromLatch.copies.push_back({ a_resources.faceLists[d][f]->Key(), face + place.headerInFace, faces.headerBytes, 0 });
					}
			}
			if (!a_in.frameCopies.empty()) {
				auto& fromFrame = frame->latched[ViewFrame::kFrameList];
				fromFrame.latch = latches.latch;
				fromFrame.copies = a_in.frameCopies;
			}
			return frame;
		}

		std::span<const std::byte> FrameBlockNow()
		{
			// Its rows past the camera (FrameParams, ratios) are what the engine's block held for first person and the reflection faces. The faces'
			// ratios are written after.
			return std::as_bytes(std::span(&Snapshot::FrameCamera::Main().data, 1));
		}

		void PerFrameBlock(const DCLF::ShadowCameras::Camera& a_camera, std::span<const std::byte> a_frame, bool a_jitter, const PreviousCamera* a_previous, std::byte* a_out)
		{
			std::memcpy(a_out, a_frame.data(), DCLF::ShadowCameras::kBlockBytes);
			auto* out = reinterpret_cast<float*>(a_out);
			Snapshot::FrameCamera::Previous previous{};
			if (a_previous)
				previous = { a_previous->viewProjUnjittered, a_previous->eye };
			const RE::NiPoint3 eye{ a_camera.eye[0], a_camera.eye[1], a_camera.eye[2] };
			// Render-owned, as the main view's.
			const std::array<float, 2> jitter = a_jitter ? Snapshot::FrameCamera::Jitter() : std::array<float, 2>{};
			Snapshot::FrameCamera::WriteCamera(a_camera.view, a_camera.proj, a_camera.viewProj, eye, jitter, a_previous ? &previous : nullptr, out);
			if (!a_previous)
				Snapshot::FrameCamera::WriteFullSizeRatios(Snapshot::Core().drClampOffset, out);
		}
	}

	void IndirectDraws::Impl::LatchViewShadowVolumes(const ViewFrame& a_shape, const org::RunRef& a_run)
	{
		const auto& latch = *a_shape.latch;
		const auto& layout = a_shape.latchLayout;
		// The frame's shadow maps are drawn before the main depth, so these are the volumes the colour commit samples later.
		viewShadowVolumes.clear();
		Api::SampleLightVolumes(viewShadowVolumes);
		if (viewShadowVolumes.size() > layout.shadowVolumes) {
			if (hostedCommit.host != kNoEpoch)
				++revisions.latchClamped[hostedCommit.host];
			viewShadowVolumes.resize(layout.shadowVolumes);
		}
		const std::uint32_t header[4] = { static_cast<std::uint32_t>(viewShadowVolumes.size()), 0, 0, 0 };
		latch.Write(a_run, layout.ShadowVolumeOffset(), std::as_bytes(std::span(header)));
		if (!viewShadowVolumes.empty())
			latch.Write(a_run, layout.ShadowVolumeOffset() + kSunRegionHeader, std::as_bytes(std::span(viewShadowVolumes)));
	}

	void IndirectDraws::Impl::CommitView(const ViewFrame& a_shape, std::span<const ViewFace> a_faces, std::uint32_t a_inputs, const ViewFamilyRows* a_rows)
	{
		const auto& traits = TraitsOf(a_shape.kind);
		const org::RunRef latchRun = org::host::CurrentRun(*RenderGraphRuntime::Get().Host());
		const auto& latchBlock = *a_shape.latch;
		const auto& layout = a_shape.latchLayout;
		const auto& map = *a_shape.map;
		const auto region = static_cast<std::uint32_t>(latchBlock.Offset(latchRun));
		// None of the frame's draws is in a slot the tables gained since the map was made.
		const std::uint32_t slots = std::min(std::max(static_cast<std::uint32_t>(map.size()), InstalledPipelineSlots()), layout.slots);
		// Written only when this run's region holds another shape's.
		auto& held = viewShapeRegions[a_shape.kind.index].Of(latchRun, a_shape.latch, a_shape.map, slots);
		TracyCZoneN(mapsZone, "CS.DCLF.View.Maps", true);
		TracyCZoneValue(mapsZone, slots);
		if (!Draws::LatchRegionsHeld::Hold(held, 0))
			WriteBucketMap(latchBlock, latchRun, layout.MapOffset(), map, slots);
		TracyCZoneEnd(mapsZone);
		TracyCZoneN(facesZone, "CS.DCLF.View.Faces", true);
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		auto& state = View(a_shape.kind);
		auto* own = state.resources.get();
		std::vector<std::uint32_t> table;
		if (TakesShadowVolumes(traits))
			LatchViewShadowVolumes(a_shape, latchRun);
		// One scan for every face, with face 0's dispatch. A face not drawn tests nothing.
		static const ViewFace kNotDrawn{};
		const bool anyDrawn = std::any_of(a_faces.begin(), a_faces.begin() + std::min<std::size_t>(a_faces.size(), traits.faces), [](const ViewFace& a_face) { return a_face.drawn; });
		for (std::uint32_t f = 0; f < traits.faces; ++f) {
			const auto& face = f < a_faces.size() ? a_faces[f] : kNotDrawn;
			if (!Draws::LatchRegionsHeld::Hold(held, 1 + f)) {
				table.clear();
				for (const auto& bucket : a_shape.buckets) {
					table.push_back(f * a_shape.sequenceDraws + bucket.first);
					table.push_back(bucket.capacity);
				}
				if (!table.empty())
					latchBlock.Write(latchRun, layout.TableOffset(f), std::as_bytes(std::span(table)));
			}
			const std::uint32_t inputs = face.drawn ? a_inputs : 0u;
			BuildDrawsLatch latch{};
			latch.dispatch[0] = f == 0 && anyDrawn ? Draws::InputGroups(a_inputs) : 0u;
			latch.dispatch[1] = 1;
			latch.dispatch[2] = 1;
			latch.drawCount = inputs;
			latch.cullFlags = traits.OverMainView() ? 0u : 1u;  // near plane included, 0 for untested
			latch.viewBits = traits.viewBits;
			latch.visibilityStamp = frameNumber & kFrustumStampMask;
			latch.placementsIndex = FrameValues::Get().PlacementsIndex();
			latch.fadeSeedsIndex = CullBindingIndex(Api::CullBindingSlot::RootSeeds, *scene, frameNumber, Adopted());
			PayloadLatch(*InstalledPayload(), latch);
			LatchCullCamera(latch, face.viewProj, face.eye);
			LatchMapHide(latch);
			latch.bucketMapOffset = region + layout.MapOffset();
			latch.bucketTableOffset = region + layout.TableOffset(f);
			if (TakesShadowVolumes(traits)) {
				latch.localShadowOffset = region + layout.ShadowVolumeOffset();
				latch.strictGatesIndex = CullBindingIndex(Api::CullBindingSlot::StrictGates, *scene, frameNumber, Adopted());
			}
			latchBlock.WriteValue(latchRun, f * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)), latch);
			if (!face.block.empty())
				latchBlock.Write(latchRun, layout.FaceOffset(f), face.block);
			for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
				if (!a_shape.faces[d].pipeline.valid())
					continue;
				const auto& faces = Extensions::DrawFamilies()[d].faces;
				const auto& place = Extensions::DrawFamilyFacePlace(d);
				auto& written = state.faces[d];
				// Without rows the face reads zeros. A copy's region keeps what its last run wrote, which names another frame's rows.
				written.faceRow.assign(faces.rowBytes, std::byte{});
				written.faceHeader.assign(faces.headerBytes, std::byte{});
				if (a_rows && own && !(*a_rows)[d].empty()) {
					Api::DrawFamilyFaceWrite write{ (*a_rows)[d], RefOf(Adopted().Of(own->faceLists[d][f])), face.drawn, written.faceRow, written.faceHeader };
					faces.face(write);
				}
				latchBlock.Write(latchRun, layout.FaceOffset(f) + place.rowInFace, written.faceRow);
				latchBlock.Write(latchRun, layout.FaceOffset(f) + place.headerInFace, written.faceHeader);
			}
		}
		TracyCZoneEnd(facesZone);
		ZoneNamedN(recordZone, "CS.DCLF.View.FrameRecord", true);
		if (own && own->frameConstants) {
			// The faces' programs read no other frame slot.
			const auto& adopted = Adopted();
			CommitUploads uploads(commitStagedPool, adopted);
			LatchedUploads frame(a_shape.latched[ViewFrame::kFrameList], uploads, latchRun);
			// Such as Deferred's sun cascades at t98.
			if (const auto frameBuffers = own->frameBuffers.Load()) {
				for (const auto& frameBuffer : *frameBuffers) {
					LatchFrameBuffer(frame, frameBuffer);
					state.frameTextures[frameBuffer.textureRegister] = frameBuffer.copy->GetSRVInfo(0).slot.index;
				}
			}
			const auto shared = SharedDataBlock(), feature = FeatureDataBlock();
			const std::uint32_t psMask = (1u << kPerFrameVertexRegister) | (shared.empty() ? 0u : 1u << kSharedDataRegister) | (feature.empty() ? 0u : 1u << kFeatureDataRegister);
			const std::uint32_t vsMask = (1u << kPerFrameVertexRegister) | (1u << kFrameFogRegister) | (psMask & kStageSharedBlocks);
			const DrawBindings record = FrameRecordOf(own->frameConstantsAddress, own->frameConstantsRef, *own->frameBlocks, vsMask, psMask, state.frameTextures, *InstalledPayload(),
				{ FrameValues::Get().PlacementsIndex(), FrameValues::Get().PalettesIndex(), FrameValues::Get().ShadingIndex() }, adopted, *scene, frameNumber);
			// A record per face, naming its camera block at VS and PS b12.
			std::array<DrawBindings, kMaxViewFaces> records;
			const std::uint32_t faces = std::min(own->frameBlocks->faces, kMaxViewFaces);
			for (std::uint32_t f = 0; f < faces; ++f) {
				records[f] = record;
				const auto indices = own->frameBlocks->FaceIndices(f);
				std::ranges::copy(indices, records[f].frameBlocks);
			}
			frame(own->frameConstants, records.data(), sizeof(DrawBindings) * faces, std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes);
			if (own->frameBlocks->textures)
				own->frameBlocks->textures->Write(latchRun, record.textures);
			frame(own->frameConstants, shared.data(), shared.size(), FrameSlotOffset(true, kSharedDataRegister));
			frame(own->frameConstants, feature.data(), feature.size(), FrameSlotOffset(true, kFeatureDataRegister));
			ZeroSharedLightOnce(uploads, own->frameConstants, own->sharedLightZeroed);
			LatchFrameRows(frame, own->frameConstants, traits.viewBits);
			(void)frame.Finish();
		}
	}

	ExecutionOwners IndirectDraws::Impl::EpochOwners()
	{
		auto owners = ExecutionOwners::Make();
		if (!owners)
			return owners;
		owners.Add(adoptedSnapshot);
		return owners;
	}
}
