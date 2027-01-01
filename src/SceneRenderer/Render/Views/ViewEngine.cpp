// Core's calls for features that take an engine view. Render thread, except ViewDrawable and ViewSlotReady, which run in the scene
// lane's commit, and ViewCovered.

#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Direct/ViewSites.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Resources/FrameRecords.h"

#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <OpenRenderGraph/Host/HostAccess.h>

namespace SceneRenderer
{
	const ViewEpochState* IndirectDraws::ViewState(Api::ViewSetId a_view) const
	{
		return impl ? &impl->View(a_view) : nullptr;
	}

	const TargetFormats* IndirectDraws::MainTargetFormats() const
	{
		return impl ? &impl->formats : nullptr;
	}

	bool IndirectDraws::SetViewTargets(Api::ViewSetId a_view, const ForwardTargets& a_targets)
	{
		auto& state = impl->View(a_view);
		if (a_targets == state.targets)
			return false;
		state.targets = a_targets;
		state.laneTargets.Publish(std::make_shared<const ForwardTargets>(a_targets));
		return true;
	}

	void IndirectDraws::PostViewInputs()
	{
		impl->PostRevisionInputs();
	}

	void IndirectDraws::SetViewDepthRange(Api::ViewSetId a_view, float a_range)
	{
		if (a_range > 0.0f && a_range != ViewDepthRange(a_view)) {
			impl->View(a_view).depthRange = a_range;
			impl->PostRevisionInputs();
		}
	}

	float IndirectDraws::ViewDepthRange(Api::ViewSetId a_view) const
	{
		return impl ? impl->DepthRangeOf(a_view) : Extensions::ViewEntryOf(a_view).shape.depthRange;
	}

	namespace
	{
		/** @brief Any thread. The view leaves out the pass's lighting technique. */
		bool LeftOut(const ViewEpochState& a_state, std::uint32_t a_passDescriptor)
		{
			return (a_state.techniquesLeftOut.load(std::memory_order_relaxed) >> ((a_passDescriptor >> 24) & 0x3f)) & 1;
		}
	}

	IndirectDraws::ViewPipelineCounts IndirectDraws::ResolveViewPipelines(Api::ViewSetId a_view, const SceneTables& a_tables, const PipelineCatalog* a_catalog,
		std::span<const std::uint8_t> a_wanted)
	{
		auto& state = impl->View(a_view);
		const std::uint64_t leftOut = state.techniquesLeftOut.load(std::memory_order_relaxed);
		// Nothing else feeds the answer.
		const std::uint32_t generation = Scene::FrameView::Get().GetTablesGeneration();
		const std::uint64_t revision = a_catalog ? a_catalog->revision : 0;
		if (const auto& last = state.resolved; last && last->tablesGeneration == generation && last->pipelinesStamp == a_tables.pipelinesStamp &&
											   last->catalogRevision == revision && last->leftOut == leftOut && last->targets == state.targets &&
											   last->used == a_tables.usedPipelineBits && std::ranges::equal(last->wanted, a_wanted))
			return last->counts;
		ViewPipelineCounts counts;
		decltype(state.forwardKeys) used;
		for (std::size_t p = 0; p < a_tables.pipelines.size(); ++p) {
			ForwardPipelineKey key;
			if ((!a_wanted.empty() && !a_wanted[p]) || !ViewForwardKey(a_view, a_tables, p, leftOut, key))
				continue;
			++counts.slots;
			used.insert(key);
			counts.ready += ForwardPipelineOf(a_catalog, key, state.targets).valid() ? 1u : 0u;
		}
		if (used != state.forwardKeys) {
			DrawPipelines::Get().PostUsedForwardKeys(a_view, false, used.values());
			state.forwardKeys = std::move(used);
		}
		state.resolved = ViewEpochState::ResolvedPipelines{ generation, a_tables.pipelinesStamp, revision, leftOut, state.targets, a_tables.usedPipelineBits,
			std::vector<std::uint8_t>(a_wanted.begin(), a_wanted.end()), counts };
		return counts;
	}

	bool IndirectDraws::SetUpView(Api::ViewSetId a_view)
	{
		return impl && impl->SetupView(a_view);
	}

	bool IndirectDraws::ImportViewTarget(Api::ViewSetId a_view, ID3D11Texture2D* a_texture)
	{
		if (!impl)
			return false;
		// kPOST_ZPREPASS_COPY, or the engine's colour target with DCLF's own depth.
		switch (Extensions::ViewEntryOf(a_view).shape.targets) {
		case Api::ViewTargets::MainView:
			return impl->ImportViewDepthTarget(a_view);
		case Api::ViewTargets::Owned:
			return impl->ImportViewOwnedTarget(a_view);
		default:
			return impl->ImportViewColourTarget(a_view, a_texture);
		}
	}

	void IndirectDraws::SetViewOwnedTarget(Api::ViewSetId a_view, const FrameAnchors::Texture& a_target)
	{
		impl->View(a_view).ownedTarget = a_target;
	}

	struct IndirectDraws::ViewDrawsCapture
	{
		::Snapshot::VersionHolds::Held<Impl::SceneSnapshot, "a view's captured draws"> scene;
		decltype(ViewFrame::map) map;
		org::async::KeptElements<BindlessPlacement> rows;  // null before the frame's placements are in
		std::uint32_t viewBits = 0;
	};

	std::shared_ptr<const IndirectDraws::ViewDrawsCapture> IndirectDraws::CaptureViewDraws(Api::ViewSetId a_view, std::uint32_t a_epoch, ViewDrawsSeen& a_seen) const
	{
		const std::uint32_t epoch = ViewEpochsOf(a_view).epochs[a_epoch];
		const auto* revision = impl->AdoptedRevision();
		const auto shape = revision ? revision->shapes[epoch].view : nullptr;
		const auto& scene = impl->adoptedSnapshot;
		const auto draws = scene ? scene->draws.Shared() : nullptr;
		if (!impl->EpochCovered(epoch) || !shape || !draws || !draws->main || !draws->tables)
			return nullptr;
		const auto map = shape->map;
		if (!map)
			return nullptr;
		const auto same = [](const std::weak_ptr<const void>& a_left, const std::shared_ptr<const void>& a_right) {
			return !a_left.owner_before(a_right) && !a_right.owner_before(a_left);
		};
		if (a_seen.rows && same(a_seen.draws, draws) && same(a_seen.map, map))
			return nullptr;
		auto rows = FrameValues::Get().SharedRowsIfDone();
		if (!rows && same(a_seen.draws, draws) && same(a_seen.map, map))
			return nullptr;
		a_seen = { draws, map, static_cast<bool>(rows) };
		// A scene ends on the builder, wherever the capture is dropped.
		auto* owner = impl.get();
		return { new ViewDrawsCapture{ scene, map, std::move(rows), TraitsOf(a_view).viewBits }, [owner](const ViewDrawsCapture* a_capture) {
					// First, since the builder may drop what it is given at once, and must hold the last reference then.
					auto held = a_capture->scene;
					delete a_capture;
					owner->retiredSnapshots.Push(held.Take());
					WakeSnapshotBuilder();
				} };
	}

	bool IndirectDraws::VisitViewDraws(const ViewDrawsCapture& a_draws, std::uint32_t a_objectFlags, ViewBounds& a_bounds, const std::function<void(const ViewDraw&)>& a_visit)
	{
		DCLF_ZONE("CS.DCLF.View.VisitDraws");
		const auto& payload = *a_draws.scene->draws->main;
		const auto& tables = *a_draws.scene->draws->tables;
		const auto& map = *a_draws.map;
		const std::uint32_t flags = a_objectFlags | kInputDrawable;
		const auto lookups = a_draws.scene->publication ? a_draws.scene->publication->lookups : nullptr;
		const auto versionOf = [&](std::uint32_t a_material) {
			const std::uint64_t record = a_material < tables.materialVersion.size() ? tables.materialVersion[a_material] : 0u;
			const std::uint64_t textures = lookups && a_material < lookups->materials.size() ? lookups->materials[a_material].version : 0u;
			return textures << 32 | record;
		};
		const auto* rows = a_draws.rows.get();
		decltype(a_bounds.byObject) bounds;
		bool missing = false;
		const auto visit = [&](const DrawInput& a_input) {
			if ((a_input.flags & flags) != flags || !(a_input.view.mask & a_draws.viewBits) || a_input.objectIndex >= tables.objects.size())
				return;
			// By the tables' pipeline slot. The input's own index is the main set's.
			const auto& object = tables.objects[a_input.objectIndex];
			if (object.pipelineIndex >= map.size() || map[object.pipelineIndex] == kNoBucket)
				return;
			const void* geometry = a_input.objectIndex < tables.objectGeometry.size() ? tables.objectGeometry[a_input.objectIndex] : nullptr;
			const std::uint64_t vertices = object.geometryIndex < tables.geometryImports.size() ? tables.geometryImports[object.geometryIndex].vertexContents : 0;
			ViewBounds::Bound bound{ geometry, vertices };
			if (const auto known = a_bounds.byObject.find(a_input.objectIndex); known != a_bounds.byObject.end() && known->second.geometry == geometry && known->second.vertices == vertices)
				bound.value = known->second.value;
			else {
				if (!rows || a_input.objectIndex >= rows->size()) {
					missing = true;
					return;
				}
				const auto& now = (*rows)[a_input.objectIndex].bound;
				bound.value = { now[0], now[1], now[2], now[3] };
			}
			bounds.insert_or_assign(a_input.objectIndex, bound);
			a_visit({ a_input.objectIndex, versionOf(object.materialIndex), bound.value });
		};
		if (payload.resident.elements)
			payload.resident.elements->ForEachSpan(0, payload.resident.Count(), [&](const DrawInput* a_data, std::size_t a_count, std::size_t) {
				for (std::size_t i = 0; i < a_count; ++i)
					visit(a_data[i]);
			});
		a_bounds.byObject = std::move(bounds);
		return !missing;
	}

	IndirectDraws::ViewInputsTaken IndirectDraws::TakeViewInputs(Api::ViewSetId a_view, ViewInputsFrom a_from, ViewListed& a_listed)
	{
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		a_listed = {};
		if (a_from == ViewInputsFrom::ColourThisFrame) {
			if (impl->committedFrame[kAsyncColour] != frameNumber || Scene::FrameView::Get().NotDrawingYet())
				return ViewInputsTaken::Stale;
			return ViewInputsTaken::Taken;
		}
		// Stale unless this frame's depth commit ran on the adopted set.
		const auto main = impl->resources;
		const auto& depthCommit = main ? main->depthCommitted : Resources::Committed{};
		if (!main || !impl->scene || depthCommit.frame != frameNumber || depthCommit.adoptedSerial != impl->Adopted().Serial())
			return ViewInputsTaken::Stale;
		const auto* draws = impl->InstalledDraws();
		const MainPayload* listed = impl->InstalledPayload() && draws ? draws->main.get() : nullptr;
		if (!listed)
			return ViewInputsTaken::Stale;
		// Without the shadow frame inputs after the main part.
		a_listed.inputs = static_cast<std::uint32_t>(listed->resident.Count());
		// A DepthThisFrameTargetAfter view imports its target only after taking its inputs.
		const auto& resources = impl->View(a_view).resources;
		if (a_from == ViewInputsFrom::DepthThisFrame && (!resources || !resources->target))
			return ViewInputsTaken::NoTarget;
		return ViewInputsTaken::Taken;
	}

	namespace
	{
		/**
		 * @brief A view's frame textures, t16 and up, from this frame's sources only. What is older or belongs to the main camera (Light Limit
		 * Fix's clusters) reads null. A published texture is read by its graph id, which orders the read after its producer.
		 */
		void ResolveViewFrameTextures(ViewEpochState& a_state)
		{
			a_state.frameTextures.fill(kInvalidIndex);
			const auto frameTextures = Extensions::RegisteredFrameTextures();
			const auto frameTextureAt = Extensions::FrameTextureIndices();
			for (std::uint32_t t = kPixelTextureSlots; t < kTextureRegisters; ++t) {
				const auto at = frameTextureAt[t];
				const auto* const texture = at != Extensions::kNoFrameTexture && at < frameTextures.size() ? &frameTextures[at] : nullptr;
				a_state.frameTextures[t] = FrameTextureAt(texture, t, true);
			}
		}
	}

	IndirectDraws::ViewSubmit IndirectDraws::Impl::CommitHostedView(ViewKind a_view, std::uint32_t a_epoch, const IndirectDraws::ViewListed& a_listed,
		std::span<const ViewFace> a_faces)
	{
		auto& commit = hostedCommit;
		// Only inside the host's commit, before its recording is submitted.
		if (commit.host == kNoEpoch || commit.host != EpochTraitsOf(a_epoch).hostedBy || !commit.owners)
			return ViewSubmit::NoRevision;
		// Coverage was decided before the engine drew.
		const auto* revision = AdoptedRevision();
		const auto shape = revision ? revision->shapes[a_epoch].view : nullptr;
		if (!EpochCovered(a_epoch) || !shape)
			return ViewSubmit::NoRevision;
		if (a_faces.empty())
			return ViewSubmit::Submitted;  // the host has a recording variant without this epoch
		auto& owners = *commit.owners;
		auto& state = View(a_view);
		const bool ownFrame = state.resources && state.resources->frameConstants;
		if (ownFrame) {
			DCLF_ZONE("CS.DCLF.HostedView.FrameTextures");
			ResolveViewFrameTextures(state);
		}
		ViewFamilyRows rows{};
		const bool trees = TraitsOf(a_view).trees;
		if (trees) {
			DCLF_ZONE("CS.DCLF.HostedView.FaceRows");
			rows = ViewFaceRows(a_view, *shape, owners);
		}
		DCLF_ZONE("CS.DCLF.HostedView.CommitView");
		CommitView(*shape, a_faces, a_listed.inputs, trees ? &rows : nullptr);
		commit.drawn |= 1u << a_epoch;
		return ViewSubmit::Submitted;
	}

	void IndirectDraws::Impl::PostHostedView(ViewKind a_view, std::uint32_t a_epoch, std::span<const ViewFace> a_faces)
	{
		const auto* revision = AdoptedRevision();
		const auto shape = revision ? revision->shapes[a_epoch].view : nullptr;
		const auto& state = View(a_view);
		if (!shape || !state.resources)
			return;
		const auto& traits = TraitsOf(a_view);
		if (!Extensions::ViewInCpuPipeline(a_view))
			return;
		const auto type = Direct::ViewTypeOfSet(a_view);
		// From the same values CommitView latches.
		std::vector<Direct::CullView> faces;
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		auto keep = std::make_shared<std::vector<std::shared_ptr<const void>>>();
		std::shared_ptr<const std::vector<GpuShadowVolume>> volumes;
		std::shared_ptr<const Direct::StrictGates> strict;
		if (TakesShadowVolumes(traits)) {
			// Copied, since the culls read them after the next commit has sampled its own.
			volumes = std::make_shared<const std::vector<GpuShadowVolume>>(viewShadowVolumes);
			keep->push_back(volumes);
			if (scene && (strict = Direct::FrameStrictGates(*scene, frameNumber)))
				keep->push_back(strict);
		}
		for (std::uint32_t f = 0; f < a_faces.size() && f < traits.faces; ++f) {
			if (!a_faces[f].drawn)
				continue;
			BuildDrawsLatch latch{};
			latch.cullFlags = traits.OverMainView() ? 0u : 1u;
			latch.visibilityStamp = frameNumber & kFrustumStampMask;
			LatchCullCamera(latch, a_faces[f].viewProj, a_faces[f].eye);
			LatchMapHide(latch);
			auto& cull = faces.emplace_back(Direct::CullViewOfLatch(type, f, latch));
			if (volumes) {
				cull.shadowVolumes = volumes->data();
				cull.shadowVolumeCount = static_cast<std::uint32_t>(volumes->size());
				cull.strict = strict.get();
			}
		}
		std::vector<Direct::HostedFaceDraw> families;
		const auto& view = *state.resources;
		const auto& adopted = Adopted();
		for (std::size_t d = 0; traits.trees && d < Extensions::kDrawFamilies; ++d) {
			const auto& drawn = shape->faces[d];
			if (!Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)) || !drawn.pipeline.valid() || !drawn.groups)
				continue;
			for (const auto& face : faces) {
				const auto& list = view.faceLists[d][face.viewIndex];
				if (!list || !adopted.Names(list))
					continue;
				const auto& version = adopted.Of(list).version;
				if (!version || !version->buffer)
					continue;
				families.push_back({ static_cast<std::uint32_t>(d), face.viewIndex, view.faceRowsRef[d][face.viewIndex], version->buffer->GetAPIResource().GetHandle(),
					drawn.pipeline, drawn.signature });
				keep->push_back(version);
			}
		}
		Direct::HostedViewCommit commit{ type, shape, state.resources, faces, families, std::move(keep) };
		Direct::HostedViewCommitted(commit);
	}

	namespace
	{
		/** @brief At EpochBefore or EpochCommit. */
		void RunEpochWork(Api::ViewSetId a_view, Api::ViewPoint a_point, std::vector<std::shared_ptr<const void>>* a_owners = nullptr)
		{
			const auto& work = Extensions::ViewEntryOf(a_view).work[static_cast<std::size_t>(a_point)];
			if (work.empty())
				return;
			const auto& frame = Scene::FrameView::Get();
			const Api::ViewPointContext context{ frame.SceneStep(), &frame.GetTables(), FrameCatalog(), a_owners };
			for (const auto run : work)
				run(context);
		}
	}

	IndirectDraws::ViewSubmit IndirectDraws::Impl::SubmitDirectViewEpoch(ViewKind a_view, std::uint32_t a_epoch, RenderGraphRuntime::Segment a_segment,
		std::span<const ViewFace> a_faces)
	{
		if (!a_faces.empty() || !EpochCovered(a_epoch))
			return IndirectDraws::ViewSubmit::NoRevision;
		auto owners = EpochOwners();
		if (!owners)
			return IndirectDraws::ViewSubmit::NoOwners;
		bool reached = false;
		const auto revision = RevisionOf(a_epoch);
		RunEpochWork(a_view, Api::ViewPoint::EpochBefore, &owners.List());
		const bool ok = Direct::ExecuteEpoch(a_segment, [&] {
			RunEpochWork(a_view, Api::ViewPoint::EpochCommit);
			reached = Direct::FirstPersonColourReached();
			if (revision && revision.recordings && !revision.recordings->recordings.empty())
				SubmitRevisionRecording(a_epoch, *revision.recordings, 0);
			owners.Seal(scene.get()); }, owners.Handle());
		if (!ok)
			return IndirectDraws::ViewSubmit::Failed;
		return reached ? IndirectDraws::ViewSubmit::Submitted : IndirectDraws::ViewSubmit::NoRevision;
	}

	IndirectDraws::ViewSubmit IndirectDraws::SubmitViewEpoch(Api::ViewSetId a_view, std::uint32_t a_epoch, const ViewListed& a_listed,
		std::span<const ViewFace> a_faces)
	{
		const auto& epochs = ViewEpochsOf(a_view);
		const std::uint32_t epoch = epochs.epochs[a_epoch];
		// The host's recording carries a hosted epoch's passes. In CPU mode the depth site draws the view.
		if (EpochTraitsOf(epoch).hostedBy != kNoEpoch) {
			const auto submitted = impl->CommitHostedView(a_view, epoch, a_listed, a_faces);
			// A GPU-driven frame posts only first person, whose forward part the CPU draws.
			const bool posted = Draws::CpuFrame() || TraitsOf(a_view).OverMainView();
			if (!posted || submitted != ViewSubmit::Submitted || a_faces.empty())
				return submitted;
			impl->PostHostedView(a_view, epoch, a_faces);
			return submitted;
		}
		if (impl->hostedCommit.host != kNoEpoch) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::error("[DCLF] the {} epoch was submitted inside the {} epoch's commit, which only its hosted epochs commit into", EpochTraitsOf(epoch).name,
					EpochTraitsOf(impl->hostedCommit.host).name);
			return ViewSubmit::Failed;
		}
		// Only first person's colour, which draws what its depth pass culled.
		if (Draws::CpuFrame())
			return impl->SubmitDirectViewEpoch(a_view, epoch, epochs.segments[a_epoch], a_faces);
		// Coverage was decided before the engine drew.
		const auto revision = impl->RevisionOf(epoch);
		if (!revision)
			return ViewSubmit::NoRevision;
		std::shared_ptr<const ViewFrame> shape;
		if (!a_faces.empty())
			shape = revision.shape.view;
		auto& state = impl->View(a_view);
		const bool ownFrame = !a_faces.empty() && state.resources && state.resources->frameConstants;
		auto owners = impl->EpochOwners();
		if (!owners)
			return ViewSubmit::NoOwners;
		if (ownFrame)
			ResolveViewFrameTextures(state);
		ViewFamilyRows rows{};
		const bool trees = !a_faces.empty() && TraitsOf(a_view).trees;
		if (trees)
			rows = impl->ViewFaceRows(a_view, *shape, owners.List());
		// The CPU draws first person's forward part. Its run is handed to the epoch's late pass ahead of execution.
		const bool handedOff = a_faces.empty() && TraitsOf(a_view).OverMainView() && Direct::FirstPersonColourReached();
		RunEpochWork(a_view, Api::ViewPoint::EpochBefore, &owners.List());
		const bool ok = RenderGraphRuntime::Get().ExecuteEpoch(epochs.segments[a_epoch], [&](org::RenderGraph&) {
			RunEpochWork(a_view, Api::ViewPoint::EpochCommit);
			if (!a_faces.empty())
				impl->CommitView(*shape, a_faces, a_listed.inputs, trees ? &rows : nullptr);
			else if (const auto& frame = revision.shape.view; frame && frame->latch) {
				// Without faces nothing commits the view's latch, and a pass that reads it must not get an earlier submission's values.
				frame->latch->Zero(org::host::CurrentRun(*RenderGraphRuntime::Get().Host()));
			}
			impl->SubmitRevisionRecording(epoch, *revision.recordings, 0);
			owners.Seal(impl->scene.get());
			Direct::AdoptSiteRun(); }, owners.Handle());
		if (!ok && handedOff)
			Direct::ForwardHandOffCancel();
		if (!ok)
			return ViewSubmit::Failed;
		return ViewSubmit::Submitted;
	}

	bool IndirectDraws::ViewCovered(Api::ViewSetId a_view) const
	{
		return impl && impl->View(a_view).covered;
	}

	bool IndirectDraws::ViewDrawable(Api::ViewSetId a_view) const
	{
		// A capability, not a per-frame state: each member still waits for its own pipelines.
		if (!impl || !Extensions::ViewRegistered(a_view))
			return false;
		const auto targets = impl->View(a_view).laneTargets.Read();
		return targets && targets->colour != DXGI_FORMAT_UNKNOWN;
	}

	bool IndirectDraws::ForwardPipelineLost(const SceneTables& a_tables, const PipelineCatalog& a_last, const PipelineCatalog* a_catalog, std::size_t a_pipeline) const
	{
		return impl && std::ranges::any_of(ViewSlots(), [&](const auto& a_slot) {
			const auto targets = impl->View(a_slot.view).laneTargets.Read();
			ForwardPipelineKey key;
			return targets && ViewForwardKey(a_slot.view, a_tables, a_pipeline, 0, key) && ForwardPipelineOf(&a_last, key, *targets).valid() &&
			       !ForwardPipelineOf(a_catalog, key, *targets).valid();
		});
	}

	bool IndirectDraws::ViewSlotReady(Api::ViewSetId a_view, const SceneTables& a_tables, const Lookups& a_lookups, const PipelineCatalog* a_catalog, std::uint32_t a_slot) const
	{
		// From a_catalog, as the revision shapes do, never from the render thread's per-frame pipeline list.
		const auto& state = impl->View(a_view);
		const auto targets = state.laneTargets.Read();  // not the render thread's
		if (!a_catalog || !targets || targets->colour == DXGI_FORMAT_UNKNOWN || a_slot >= a_tables.objects.size())
			return false;
		const std::uint32_t p = a_tables.objects[a_slot].pipelineIndex;
		if (p >= a_tables.pipelines.size())
			return false;
		const auto& pipeline = a_tables.pipelines[p];
		const bool lod = Extensions::ViewEntryOf(a_view).membership == Api::ViewMembership::LodTechniques;
		// A forward key draws with the main set's colour pipeline.
		if (!lod && RasterForward(pipeline.rasterFlags))
			return IndirectStateValid(*a_catalog);
		// The view does not draw it, so nothing waits on it.
		if (LeftOut(state, pipeline.passDescriptor))
			return true;
		ForwardPipelineKey key;
		if (!ViewForwardKey(a_view, a_tables, p, 0, key) || !ForwardPipelineOf(a_catalog, key, *targets).valid())
			return false;
		if (lod)
			return true;
		// Building the indirect state per slot would copy every pipeline's handles.
		const auto setIndex = p < a_lookups.pipelines.size() ? a_lookups.pipelines[p].setIndex : Lookups::kNone;
		return setIndex != Lookups::kNone && ZGroupPipelineReady(*a_catalog, setIndex);
	}
}
