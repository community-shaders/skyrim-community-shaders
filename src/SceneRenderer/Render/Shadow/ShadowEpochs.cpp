// The shadow epoch's commit on the render thread, its inputs and the occlusion maps' readiness.

#include "SceneRenderer/Render/Shadow/ShadowEpochs.h"
#include "Diagnostics/History/History.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/SunVolume.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/Direct/ShadowSite.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/ExecutionOwners.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Resources/FrameRecords.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/SoleOwner.h"
#include "Utils/Zones.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <algorithm>
#include <bit>
#include <vector>

namespace SceneRenderer
{
	namespace Draws
	{
		/** @brief What every shadow view shares. The caller sets the culling flags and planes. */
		BuildDrawsLatch ShadowViewLatch(const PendingView& a_view, std::uint32_t a_inputs, std::uint32_t a_frame, std::uint32_t a_seedsIndex)
		{
			BuildDrawsLatch latch{};
			latch.dispatch[0] = InputGroups(a_inputs);
			latch.dispatch[1] = 1;
			latch.dispatch[2] = 1;
			latch.drawCount = a_inputs;
			latch.visibilityStamp = a_frame & kFrustumStampMask;  // BuildDrawsCS keeps flags in the top bits
			latch.placementsIndex = FrameValues::Get().PlacementsIndex();
			latch.fadeSeedsIndex = a_seedsIndex;
			LatchCullCamera(latch, a_view.viewProj, a_view.eye);
			return latch;
		}

		/** @brief Points the latch at the view's bucket table. */
		void WriteBucketTable(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const org::RunRef& a_latchRun, std::uint32_t a_slot,
			std::span<const ShadowBucket> a_buckets, bool a_write, BuildDrawsLatch& a_latch)
		{
			if (a_buckets.size() > a_layout.keySlots)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} shadow buckets past the latch's {} key slots", a_buckets.size(), a_layout.keySlots));
			const std::uint32_t offset = a_layout.BucketOffset(a_slot);
			a_latch.bucketTableOffset = static_cast<std::uint32_t>(a_latchBlock.Offset(a_latchRun)) + offset;
			if (!a_write || a_buckets.empty())
				return;
			std::vector<std::uint32_t> table;
			table.reserve(a_buckets.size() * 2);
			for (const auto& bucket : a_buckets) {
				table.push_back(bucket.first);
				table.push_back(bucket.capacity);
			}
			a_latchBlock.Write(a_latchRun, offset, std::as_bytes(std::span(table)));
		}

		// Render thread. Part ids are 2 * view slot for a bucket table and 2 * map row + 1 for a map row.
		LatchRegionsHeld shadowLatchRegions;

		/** @brief Points the latch at its rasterizer state's pipeline-map row. The offset includes the frame slot's base. */
		void UseShadowMapRow(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const RowBuckets& a_buckets, const org::RunRef& a_latchRun,
			std::uint32_t a_mode, std::uint32_t a_rasterState, bool a_write, BuildDrawsLatch& a_latch)
		{
			const auto& layout = a_layout;
			if (a_rasterState == 0 || a_rasterState > layout.rasterStates || a_mode >= kShadowModeCount)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("shadow view rasterizer state {} of mode {} past the latch's {} rows", a_rasterState, a_mode,
															   layout.rasterStates));
			const std::uint32_t mapRowOffset = layout.MapOffset() + layout.MapRowOf(a_mode, a_rasterState) * layout.MapRowBytes();
			a_latch.pipelineMapOffset = static_cast<std::uint32_t>(a_latchBlock.Offset(a_latchRun)) + mapRowOffset;
			if (!a_write)
				return;
			const auto& row = a_buckets.bucketOfSlot;
			if (row.size() > layout.keySlots)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} shadow key slots past the latch's {}", row.size(), layout.keySlots));
			if (!row.empty())
				a_latchBlock.Write(a_latchRun, mapRowOffset, std::as_bytes(std::span(row)));
		}

		/** @brief Points the latch at the key slots' vertex layouts. Slots past the table stay zero, so their draws use the bucket's layout. */
		void UseSlotLayouts(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const ShadowFrame& a_frame, const org::RunRef& a_latchRun,
			bool a_write, BuildDrawsLatch& a_latch)
		{
			a_latch.slotLayoutsOffset = static_cast<std::uint32_t>(a_latchBlock.Offset(a_latchRun)) + a_layout.SlotLayoutsOffset();
			if (!a_write || !a_frame.slotLayouts || a_frame.slotLayouts->empty())
				return;
			const auto& layouts = *a_frame.slotLayouts;
			const std::size_t count = std::min<std::size_t>(layouts.size(), a_layout.keySlots);
			a_latchBlock.Write(a_latchRun, a_layout.SlotLayoutsOffset(), std::as_bytes(std::span(layouts.data(), count)));
		}

		/** @brief Returns the sun's full-frustum processes' offset into the block. */
		std::uint32_t WriteSunEntryRegion(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const org::RunRef& a_latchRun,
			std::span<const SunEntryProcess> a_processes)
		{
			const auto& layout = a_layout;
			if (a_processes.size() > layout.sunProcesses)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} sun full-frustum processes past the latch's {}", a_processes.size(), layout.sunProcesses));
			const std::uint32_t header[4] = { static_cast<std::uint32_t>(a_processes.size()), 0, 0, 0 };
			a_latchBlock.Write(a_latchRun, layout.SunEntryOffset(), std::as_bytes(std::span(header)));
			if (!a_processes.empty())
				a_latchBlock.Write(a_latchRun, layout.SunEntryOffset() + kSunRegionHeader, std::as_bytes(a_processes));
			return static_cast<std::uint32_t>(a_latchBlock.Offset(a_latchRun)) + layout.SunEntryOffset();
		}

		/** @brief For ShadowLatchedCopiesPass to copy. */
		void WriteViewBlocks(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const org::RunRef& a_latchRun, std::uint32_t a_slot,
			const PendingView& a_view)
		{
			const std::uint32_t offset = a_layout.ViewBlockOffset(a_slot);
			a_latchBlock.Write(a_latchRun, offset, std::as_bytes(std::span(a_view.viewBlock)));
			// DCLFDepthRange in PerTechnique c3, which the shader applies under a [0, 1] viewport, so a change needs no new recording. z and w are
			// the caster clip texture and its texels per pixel of the view (Utility.hlsl, INTERIOR_WINDOW_CASTER).
			const auto clip = Extensions::SunCasters().ClipOf(a_slot);
			const float depthRange[4] = { a_view.minDepth, a_view.maxDepth - a_view.minDepth, std::bit_cast<float>(clip.index), clip.scale };
			a_latchBlock.Write(a_latchRun, offset + static_cast<std::uint32_t>(sizeof(a_view.viewBlock)), std::as_bytes(std::span(depthRange)));
			a_latchBlock.Write(a_latchRun, offset + static_cast<std::uint32_t>(kShadowPerFrameOffset), std::span(a_view.perFrame.data(), a_view.perFrameBytes));
		}

		/** @brief One culling dispatch for every view. X spans the input list, and Y has a group row per view of the submitted variant. */
		void WriteBuildDispatch(const org::LatchBlock& a_latchBlock, const ShadowLatchLayout& a_layout, const org::RunRef& a_latchRun, std::uint32_t a_inputs,
			std::uint32_t a_inputsIndex, const ShadowFrame& a_shape)
		{
			const std::uint32_t dispatch[4] = { Draws::InputGroups(a_inputs), ShadowBuildRows(a_shape), 1, 0 };
			a_latchBlock.Write(a_latchRun, a_layout.BuildDispatchOffset(), std::as_bytes(std::span(dispatch)));
			const std::uint32_t rowsDispatch[4] = { Draws::InputGroups(a_inputs), 1, 1, 0 };
			a_latchBlock.Write(a_latchRun, a_layout.RowsDispatchOffset(), std::as_bytes(std::span(rowsDispatch)));
			const std::uint32_t list[4] = { a_inputsIndex, a_inputs, 0, 0 };
			a_latchBlock.Write(a_latchRun, a_layout.RowsInputsOffset(), std::as_bytes(std::span(list)));
		}
	}

	bool IndirectDraws::OcclusionReady(std::uint32_t a_view, std::string_view& a_missing) const
	{
		const auto& engine = *impl->shadowEngine;
		a_missing = {};
		if (!engine.shadow || !engine.shadow->depth[OcclusionDepthTarget(a_view)]) {
			a_missing = "its target is not on the graph";
			return false;
		}
		if (!RenderGraphRuntime::Get().Host()) {
			a_missing = "there is no graph host";
			return false;
		}
		const std::uint32_t epoch = EpochOfShape(ShapeKind::Shadow, kShadowShape);
		if (!impl->EpochCovered(epoch)) {
			a_missing = "the shadow epoch is not recorded";
			return false;
		}
		// Nothing draws into the map, so it stays empty.
		if (!impl->InstalledDraws() || !impl->InstalledDraws()->shadow)
			return false;
		const auto layout = LayoutOf(engine.occlusion[a_view].view, OcclusionSlot(a_view), OcclusionModeOf(a_view), OcclusionDepthTarget(a_view));
		const auto* active = impl->AdoptedRevision();
		if (const auto variants = active ? active->shapes[epoch].shadow : nullptr; variants && !variants->shapes.empty() && variants->shapes.front()) {
			const auto layouts = LayoutOf(*variants->shapes.front());
			// Not ranges::find: the STL's vectorized search rejects an element this size under Clang.
			if (std::ranges::any_of(layouts, [&](const ShadowViewLayout& a_known) { return a_known == layout; }))
				return true;
		}
		a_missing = "the installed revision's shadow shape has no view of it";
		return false;
	}

	namespace Draws
	{
		namespace
		{
			struct ShadowCommit
			{
				ShadowResources& resources;
				const ShadowPayload& payload;
				const PayloadVersions& parts;
				const NamedVersions& adopted;
				CommitUploads& uploads;
				const ShadowFrame& target;
				const ShadowCommitInputs& in;
				const std::vector<PendingView>& pending;
				std::uint32_t frameNumber;
				IndirectDraws::ShadowStats& stats;
			};

			void CommitShadowShared(const ShadowCommit& a_commit, const std::array<bool, kShadowModeCount>& a_modeUsed,
				std::vector<std::shared_ptr<const void>>& a_frameOwners)
			{
				auto& payload = a_commit.payload;
				auto& shadowStats = a_commit.stats;
				const auto& adopted = a_commit.adopted;
				auto& uploads = a_commit.uploads;
				auto& scene = *a_commit.resources.scene;
				Api::UploadVertexStream(adopted, payload.streamRows, scene, uploads);
				Extensions::SunCasters().BeginCommit();
				Extensions::RunCommitHooks({ Api::CommitKind::Shadow, adopted, Scene::FrameView::Get().GetTables(), Scene::FrameView::Get().SceneStep(), scene, uploads, nullptr,
					a_frameOwners, &a_commit.pending });
				shadowStats.records = static_cast<std::uint32_t>(payload.materialRows.Count());
				shadowStats.skippedTexture = payload.skippedTexture;
				shadowStats.deferredPipelines = payload.deferredPipelines;
				std::size_t casterInputs = 0;
				for (std::uint32_t m = 0; m < kShadowModeCount; ++m)
					if (a_modeUsed[m])
						casterInputs += payload.ModeInputs(m);
				shadowStats.inputs = static_cast<std::uint32_t>(casterInputs);
			}

			/** @brief Gives placements without a view this frame a zero latch. Returns the drawn views as bits by index into the shape's views. */
			std::uint64_t LatchShadowViews(const ShadowCommit& a_commit, const org::RunRef& a_latchRun, const std::shared_ptr<const ShadowFrame>& a_revisionShape,
				const std::vector<ShadowViewLayout>& a_layouts, std::vector<Direct::ShadowSiteView>* a_direct)
			{
				auto& resources = a_commit.resources;
				auto& payload = a_commit.payload;
				const auto& adopted = a_commit.adopted;
				const auto& target = a_commit.target;
				const std::uint32_t frameNumber = a_commit.frameNumber;
				const org::RunRef latchRun = a_latchRun;
				const auto& layouts = a_layouts;
				auto& scene = *resources.scene;
				const auto& latchBlock = *target.latch;
				const auto& latchLayout = target.latchLayout;
				{
					DCLF_ZONE("CS.DCLF.ShadowInputs.IndexPool");
					UpdateIndexPool(adopted, *resources.pool, Scene::FrameView::Get().GetTables(), Scene::FrameView::Get().GetTablesGeneration(), latchBlock, latchRun,
						latchLayout.PoolOffset(), a_commit.uploads);
				}
				auto& held = Draws::shadowLatchRegions.Of(latchRun, target.latch, a_revisionShape, 0);
				std::uint32_t sunEntryOffset = 0;
				std::vector<bool> slotDrawn(layouts.size());
				std::uint64_t active = 0;
				const std::uint32_t seedsIndex = CullBindingIndex(Api::CullBindingSlot::RootSeeds, scene, frameNumber, adopted);
				const std::uint32_t statesIndex = CullBindingIndex(Api::CullBindingSlot::RootStates, scene, frameNumber, adopted);
				const auto roots = Extensions::RootListOf(Scene::FrameView::Get().GetTables());
				// Casters of a portal-strict light must pass its gates. Index 0 gates nothing.
				const std::uint32_t gatesIndex = CullBindingIndex(Api::CullBindingSlot::StrictGates, scene, frameNumber, adopted);
				for (const auto& view : a_commit.pending) {
					DCLF_ZONE("CS.DCLF.ShadowInputs.View");
					const std::uint32_t slot = view.slot;
					const std::uint32_t index = slot - kFirstShadowViewSlot;
					slotDrawn[index] = true;
					active |= index < 64 ? 1ull << index : 0ull;
					WriteViewBlocks(latchBlock, latchLayout, latchRun, slot, view);
					// Every view culls the whole shadow list, and its view bits pick out its mode's inputs.
					const auto inputCount = static_cast<std::uint32_t>(payload.Inputs());
					auto latch = ShadowViewLatch(view, inputCount, frameNumber, seedsIndex);
					latch.cullFlags = (view.hasViewProj ? (1u | (view.renderMode == 0xE ? kCullNoNearPlane : 0u)) : 0u) |
					                  (view.sunView ? kCullSunEntry : 0u) | KeyWordOf(view.modeIndex);
					LatchMapHide(latch);
					latch.viewBits = ShadowViewBits(view.modeIndex, view.sunView);
					if (view.sunView)
						latch.viewExcludedFeatureBits = Extensions::SunCasters().excludedCasters;
					// The latch stores root + 1, and an unlisted target draws nothing.
					if (view.focus) {
						const auto root = view.focusTarget ? roots.Find(view.focusTarget) : kNoFadeRoot;
						latch.focusRoot = root != kNoFadeRoot ? root + 1 : kFocusRootNone;
					}
					latch.cullPlaneMask = view.cullPlaneMask;
					std::memcpy(latch.cullPlanes, view.cullPlanes, sizeof(latch.cullPlanes));
					// The light's sphere and hemisphere plane take the first two plane slots. The camera frustum bounds nothing a paraboloid draws.
					if (view.parabolic) {
						latch.cullFlags |= kCullParabolic | (view.parabolicBack ? kCullParabolicBack : 0u) | (view.parabolicBothSides ? kCullParabolicBothSides : 0u);
						latch.cullPlaneMask = 0;
						std::memcpy(latch.cullPlanes[0], view.parabolicSphere.data(), sizeof(latch.cullPlanes[0]));
						std::memcpy(latch.cullPlanes[1], view.parabolicPlane.data(), sizeof(latch.cullPlanes[1]));
					}
					latch.fadeStatesIndex = statesIndex;
					if (view.portalContext && gatesIndex) {
						latch.strictGatesIndex = gatesIndex;
						latch.strictContext = view.portalContext;
					}
					ShadowPayloadLatch(a_commit.parts, latch);
					// Written once per frame.
					if (view.sunView) {
						if (!sunEntryOffset)
							sunEntryOffset = WriteSunEntryRegion(latchBlock, latchLayout, latchRun, a_commit.in.sunEntryProcesses);
						latch.sunEntryOffset = sunEntryOffset;
					}
					// The shape's state, which its buckets follow. The view's may have changed since, and its row would be shared with other buckets.
					const std::uint32_t rasterState = target.views[index].rasterState;
					const std::uint32_t mapRow = rasterState ? latchLayout.MapRowOf(view.modeIndex, rasterState) : ~0u;
					const bool rowHeld = mapRow < latchLayout.MapRows() && Draws::LatchRegionsHeld::Hold(held, std::size_t(mapRow) * 2 + 1);
					UseShadowMapRow(latchBlock, latchLayout, (*target.rows)[index], latchRun, view.modeIndex, rasterState, !rowHeld, latch);
					UseSlotLayouts(latchBlock, latchLayout, target, latchRun, !Draws::LatchRegionsHeld::Hold(held, std::size_t(latchLayout.MapRows()) * 2 + 1), latch);
					WriteBucketTable(latchBlock, latchLayout, latchRun, slot, target.views[index].buckets, !Draws::LatchRegionsHeld::Hold(held, std::size_t(slot) * 2), latch);
					latchBlock.WriteValue(latchRun, slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)), latch);
					if (a_direct)
						a_direct->push_back({ view.modeIndex == kParabolicShadowMode ? Direct::ViewType::Point : view.sunView ? Direct::ViewType::Sun :
																																Direct::ViewType::Spot,
							slot, index, latch });
				}
				for (std::size_t index = 0; index < layouts.size(); ++index)
					if (!slotDrawn[index])
						latchBlock.WriteValue(latchRun, layouts[index].slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)), BuildDrawsLatch{});
				return active;
			}

			/**
			 * @brief Latches each occlusion map whose view in the shape matches this frame's layout, and gives the others a zero latch. Returns
			 * the maps latched and adds their view bits to a_active.
			 */
			std::uint32_t LatchOcclusionViews(const ShadowCommit& a_commit, const org::RunRef& a_latchRun, const std::shared_ptr<const ShadowFrame>& a_revisionShape,
				const std::array<ShadowEngine::OcclusionState, kOcclusionViews>& a_occlusion, std::uint32_t a_maps, std::uint64_t& a_active,
				std::vector<Direct::ShadowSiteView>* a_direct)
			{
				const auto& target = a_commit.target;
				const std::uint32_t frameNumber = a_commit.frameNumber;
				const org::RunRef latchRun = a_latchRun;
				const auto& latchBlock = *target.latch;
				const auto& latchLayout = target.latchLayout;
				auto& scene = *a_commit.resources.scene;
				auto& held = Draws::shadowLatchRegions.Of(latchRun, target.latch, a_revisionShape, 0);
				const std::uint32_t seedsIndex = CullBindingIndex(Api::CullBindingSlot::RootSeeds, scene, frameNumber, a_commit.adopted);
				const std::uint32_t statesIndex = CullBindingIndex(Api::CullBindingSlot::RootStates, scene, frameNumber, a_commit.adopted);
				const auto inputCount = static_cast<std::uint32_t>(a_commit.payload.Inputs());
				const auto layouts = LayoutOf(target);
				std::uint32_t latched = 0;
				for (std::size_t index = 0; index < target.views.size(); ++index) {
					const auto& shapeView = target.views[index];
					if (!IsOcclusionMode(shapeView.modeIndex))
						continue;
					const std::uint32_t v = OcclusionOfMode(shapeView.modeIndex), slot = shapeView.slot, mode = shapeView.modeIndex;
					const auto& view = a_occlusion[v].view;
					if (!((a_maps >> v) & 1) || layouts[index] != LayoutOf(view, OcclusionSlot(v), mode, OcclusionDepthTarget(v))) {
						latchBlock.WriteValue(latchRun, slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)), BuildDrawsLatch{});
						continue;
					}
					WriteViewBlocks(latchBlock, latchLayout, latchRun, slot, view);
					// As in the engine's occlusion cull, a root the main camera faded out or has not seen yet is never drawn.
					auto latch = ShadowViewLatch(view, inputCount, frameNumber, seedsIndex);
					const auto& map = Extensions::OcclusionMapOf(v);
					latch.cullFlags = 1u | (map.minRadius ? kCullMinRadius : 0u) | (FrameGlobals::Current().fadesOn ? kCullFadeOnVisible : 0u) | KeyWordOf(mode);
					LatchMapHide(latch);
					// Skylighting's probe grid floor, as an upward-facing cull plane.
					if (map.floorHeight) {
						latch.cullPlanes[0][0] = 0.0f;
						latch.cullPlanes[0][1] = 0.0f;
						latch.cullPlanes[0][2] = 1.0f;
						latch.cullPlanes[0][3] = map.floorHeight();
						latch.cullPlaneMask = 1u;
					}
					latch.viewBits = ShadowViewBits(mode, false);
					latch.fadeStatesIndex = statesIndex;
					ShadowPayloadLatch(a_commit.parts, latch);
					const std::uint32_t mapRow = latchLayout.MapRowOf(mode, view.rasterState);
					const bool rowHeld = mapRow < latchLayout.MapRows() && Draws::LatchRegionsHeld::Hold(held, std::size_t(mapRow) * 2 + 1);
					UseShadowMapRow(latchBlock, latchLayout, (*target.rows)[index], latchRun, mode, view.rasterState, !rowHeld, latch);
					UseSlotLayouts(latchBlock, latchLayout, target, latchRun, !Draws::LatchRegionsHeld::Hold(held, std::size_t(latchLayout.MapRows()) * 2 + 1), latch);
					WriteBucketTable(latchBlock, latchLayout, latchRun, slot, shapeView.buckets, !Draws::LatchRegionsHeld::Hold(held, std::size_t(slot) * 2), latch);
					latchBlock.WriteValue(latchRun, slot * static_cast<std::uint32_t>(sizeof(BuildDrawsLatch)), latch);
					if (a_direct)
						a_direct->push_back({ Direct::OccluderViewType(v), slot, static_cast<std::uint32_t>(index), latch });
					latched |= 1u << v;
					if (index < 64)
						a_active |= 1ull << index;
				}
				return latched;
			}

			/**
			 * @brief Latches the patched frame record, and SharedData and FeatureData as they are now, since the water reflection prepasses refresh
			 * the two after the build.
			 */
			void LatchShadowConstants(const ShadowCommit& a_commit, const org::RunRef& a_latchRun)
			{
				auto& resources = a_commit.resources;
				const auto& parts = a_commit.parts;
				const auto& in = a_commit.in;
				const auto& values = FrameValues::Get();
				DrawBindings record = a_commit.payload.frameRecord;
				WriteRecordBuffers(record, parts, { values.PlacementsIndex(), values.PalettesIndex(), values.ShadingIndex() }, a_commit.adopted,
					*resources.scene, a_commit.frameNumber);
				FillEmptyRegisters(record.textures);
				WriteRecordBackings(record, resources.constantsRef, resources.constantsAddress, resources.constants->GetBufferSize(), parts);
				static_assert(kShadowFrameRecordOffset + sizeof(DrawBindings) <= kShadowArenaBlocksOffset, "the frame record overlaps the blocks after it");
				if (!std::exchange(resources.zerosStaged, true)) {
					static constexpr std::array<std::byte, kShadowZeroBlockBytes> kZeros{};
					a_commit.uploads(resources.constants, kZeros.data(), kZeros.size(), kShadowArenaBlocksOffset);
				}
				auto latched = LatchedUploads(a_commit.target.latched[ShadowFrame::kCommitList], a_commit.uploads, a_latchRun);
				latched(resources.constants, &record, sizeof(DrawBindings), kShadowFrameRecordOffset);
				const auto blocks = ShadowArenaBlocksOf();
				const auto writeBlock = [&](std::uint64_t a_offset, std::uint32_t a_size, const std::vector<std::byte>& a_bytes) {
					if (!a_size)
						return;
					if (a_bytes.size() != a_size)
						::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("a shadow commit's CS block of {} bytes for its place of {}", a_bytes.size(), a_size));
					latched(resources.constants, a_bytes.data(), a_bytes.size(), a_offset);
				};
				writeBlock(blocks.sharedData, blocks.sharedBytes, in.sharedData);
				writeBlock(blocks.featureData, blocks.featureBytes, in.featureData);
				(void)latched.Finish();
			}

			/** @brief What the frame's execution must keep alive until it retires. */
			void HoldShadowCommit(const ShadowPayload& a_payload, const std::shared_ptr<const void>& a_snapshot, std::vector<std::shared_ptr<const void>>& a_owners)
			{
				if (a_payload.rowOwners)
					a_owners.push_back(a_payload.rowOwners);
				if (a_snapshot)
					a_owners.push_back(a_snapshot);
				for (auto& owner : Scene::FrameView::Get().TakeRetiredImports())
					a_owners.push_back(std::move(owner));
			}

			/** @brief Variant 0 always covers the active views. Wider ones only fetch zero draw counts and load and store unused targets. */
			std::size_t NarrowestShadowVariant(const std::vector<std::shared_ptr<const ShadowFrame>>& a_variants, std::uint64_t a_active)
			{
				std::size_t variant = 0;
				int narrowest = 65;
				for (std::size_t v = 0; v < a_variants.size(); ++v)
					if (const auto mask = a_variants[v]->activeViews; (a_active & ~mask) == 0 && std::popcount(mask) < narrowest) {
						narrowest = std::popcount(mask);
						variant = v;
					}
				return variant;
			}

			std::size_t ShadowVariantToSubmit(const ShadowCommit& a_commit, const org::RunRef& a_latchRun, const std::vector<std::shared_ptr<const ShadowFrame>>& a_variants,
				std::uint64_t a_active)
			{
				const std::size_t variant = NarrowestShadowVariant(a_variants, a_active);
				WriteBuildDispatch(*a_commit.target.latch, a_commit.target.latchLayout, a_latchRun, static_cast<std::uint32_t>(a_commit.payload.Inputs()),
					a_commit.parts[PayloadPart::Inputs].srvIndex, *a_variants[variant]);
				return variant;
			}

			/** @brief Every 600 calls. */
			void LogShadowEpoch(const ShadowCommit& a_commit)
			{
				const auto& target = a_commit.target;
				const auto& payload = a_commit.payload;
				const auto& shadowStats = a_commit.stats;
				static std::uint32_t logged = 0;
				if (logged++ % 600 == 0) {
					std::string views;
					for (const auto& p : a_commit.pending) {
						const auto& view = target.views[p.slot - kFirstShadowViewSlot];
						views += fmt::format("{}mode {:#x} target {} slice {} at ({} {}) {}x{} {} inputs (capacity {})", views.empty() ? "" : "; ",
							p.renderMode, view.target, view.slice, view.x, view.y, view.width, view.height, payload.ModeInputs(view.modeIndex), view.capacity);
					}
					logger::info("[DCLF] shadow epoch: {} views ({} casters waiting, {} of them for a texture), {} material rows ({} in the payload): {}",
						target.views.size(), shadowStats.deferredPipelines, shadowStats.skippedTexture, shadowStats.records, a_commit.parts[PayloadPart::ShadowRows].units, views);
				}
			}
		}
	}

	std::uint32_t IndirectDraws::ExecuteShadowFrame(std::uint32_t a_maps)
	{
		DCLF_ZONE("CS.DCLF.ExecuteShadowFrame");
		auto& engine = *impl->shadowEngine;
		auto& pending = engine.pendingViews;
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		const std::uint32_t maps = engine.OcclusionSetUp(a_maps, frameNumber);
		if (pending.empty() && !maps) {
			pending.clear();
			return 0;
		}
		auto notReady = [&](ShadowNotReady a_reason) {
			shadowStats.notReady += static_cast<std::uint32_t>(pending.size());
			if (!pending.empty())
				Diagnostics::History::Note(Diagnostics::History::Kind::Skipped, "scene shadow views", fmt::format("{} views: {}", pending.size(), kShadowNotReadyNames[static_cast<std::size_t>(a_reason)]));
			shadowStats.notReadyReasons[static_cast<std::size_t>(a_reason)] += static_cast<std::uint32_t>(pending.size());
			pending.clear();
			return 0;
		};
		auto& pipelines = DrawPipelines::Get();
		if (!pipelines.Enabled() || !TicketUtilityShader() || !engine.shadow || engine.shadowPlacements.empty())
			return notReady(ShadowNotReady::Setup);
		const auto indirect = FrameShadowIndirectState();
		if (!indirect.valid) {
			engine.ShadowNotReady(ShadowEngine::ShadowWait::Pipelines, "no shadow pipeline in the set yet");
			return notReady(ShadowNotReady::Pipelines);
		}
		const auto& tables = Scene::FrameView::Get().GetTables();
		if (tables.objects.empty() || tables.shadowTechnique.size() != tables.objects.size())
			return notReady(ShadowNotReady::Tables);
		auto resources = engine.shadow;
		const auto modeUsed = engine.FrameModes();
		std::uint32_t mapsDrawn = 0;

		ShadowCommitInputs in = ShadowEngine::PrepareShadowCommit();
		const std::vector<ShadowViewLayout>& layouts = engine.shadowPlacements;
		const std::uint32_t epoch = EpochOfShape(ShapeKind::Shadow, kShadowShape);
		const auto revision = impl->RevisionOf(epoch);
		const std::shared_ptr<const ShadowPayload> ahead = impl->InstalledDraws() ? impl->InstalledDraws()->shadow : nullptr;
		if (!revision || !ahead || ahead->inputs.addresses.identity != resources.get()) {
			if (revision && impl->shadowUnbuilt++ == 0)
				logger::warn("[DCLF] the shadow epoch of frame {} has no payload for its resources in the installed publication: not submitted <- UNBUILT", frameNumber);
			return notReady(ShadowNotReady::Epoch);
		}
		const auto revisionShape = revision.shape.shadow->shapes.front();
		const ShadowFrame& target = *revisionShape;
		// To what the latch was sized for.
		if (in.sunEntryProcesses.size() > target.latchLayout.sunProcesses) {
			++impl->revisions.latchClamped[epoch];
			in.sunEntryProcesses.resize(target.latchLayout.sunProcesses);
		}
		auto owners = ExecutionOwners::Make();
		if (!owners)
			return 0;
		const bool ok = Direct::ExecuteEpoch(EpochTraitsOf(epoch).segment, [&] {
			DCLF_ZONE("CS.DCLF.ShadowInputs");
			TracyCZoneN(shadowPrepareZone, "CS.DCLF.ShadowInputs.Prepare", true);
			const ShadowPayload& payload = *ahead;
			const PayloadVersions& parts = *impl->InstalledPayload();
			Draws::HoldShadowCommit(payload, impl->adoptedSnapshot, owners.List());
			TracyCZoneEnd(shadowPrepareZone);

			const auto& adopted = impl->Adopted();
			CommitUploads uploads(impl->commitStagedPool, adopted, impl->scene ? &impl->scene->content : nullptr);
			const Draws::ShadowCommit commit{ *resources, payload, parts, adopted, uploads, target, in, pending, frameNumber, shadowStats };
			TracyCZoneN(shadowCommitZone, "CS.DCLF.ShadowInputs.CommitShared", true);
			Draws::CommitShadowShared(commit, modeUsed, owners.List());
			// A payload built before a switch to twins counts the other states' waits, so every caster waits until one has the twins.
			const bool clipPayload = payload.inputs.modeRasterStates[kSunShadowMode] == engine.readyStates[kSunShadowMode];
			const bool twins = engine.casterStates.windowClip || engine.casterStates.unculledReady;
			engine.sunWindowWaits = !twins ? 0u : clipPayload ? payload.deferredPipelines : std::max(payload.deferredPipelines, 1u);
			if (Extensions::SunCasters().mapsPending)
				engine.sunWindowWaits = std::max(engine.sunWindowWaits, 1u);
			if (twins && !engine.sunWindowWaits && !engine.sunWindowReadyLogged) {
				engine.sunWindowReadyLogged = true;
				logger::info("[DCLF] every shadow caster has its {} pipelines",
					!engine.casterStates.unculledReady ? "window-clip" : engine.casterStates.windowClip ? "window-clip and unculled" : "unculled");
			}
			TracyCZoneEnd(shadowCommitZone);

			TracyCZoneN(shadowViewsZone, "CS.DCLF.ShadowInputs.BuildViews", true);
			const org::RunRef latchRun = org::host::CurrentRun(*RenderGraphRuntime::Get().Host());
			// For the CPU pipeline's shadow site.
			const bool cpuFrame = Draws::CpuFrame();
			std::vector<Direct::ShadowSiteView> directViews;
			TracyCZoneN(latchViewsZone, "CS.DCLF.ShadowInputs.LatchViews", true);
			std::uint64_t active = Draws::LatchShadowViews(commit, latchRun, revisionShape, layouts, cpuFrame ? &directViews : nullptr);
			TracyCZoneEnd(latchViewsZone);
			TracyCZoneN(occlusionZone, "CS.DCLF.ShadowInputs.Occlusion", true);
			mapsDrawn = Draws::LatchOcclusionViews(commit, latchRun, revisionShape, engine.occlusion, maps, active, cpuFrame ? &directViews : nullptr);
			TracyCZoneEnd(occlusionZone);
			TracyCZoneN(constantsZone, "CS.DCLF.ShadowInputs.Constants", true);
			Draws::LatchShadowConstants(commit, latchRun);
			TracyCZoneEnd(constantsZone);
			engine.lastActiveViews = active;
			// In one frame they would overwrite each other's draws.
			if (revisionShape) {
				std::vector<std::uint32_t> ownersSeen;
				const auto& views = revisionShape->views;
				for (std::size_t v = 0; v < views.size() && v < 64; ++v) {
					if (!((active >> v) & 1) || views[v].slot >= resources->drawArgsOwner.size())
						continue;
					const std::uint32_t owner = resources->drawArgsOwner[views[v].slot];
					static std::uint32_t reported = 0;
					if (std::ranges::find(ownersSeen, owner) != ownersSeen.end() && reported++ < 8)
						logger::error("[DCLF] shadow views that share draw arguments drew in one frame (slot {})", views[v].slot);
					ownersSeen.push_back(owner);
				}
			}
			// The CPU pipeline's recording holds only the latched and index pool copies. The frame's first DCLF epoch scatters the frame values
			// before any pass reads them, in a run that is submitted.
			if (!cpuFrame || (revision.recordings && !revision.recordings->recordings.empty())) {
				FrameValues::Get().LatchScatter(latchRun);
				impl->SubmitRevisionRecording(epoch, *revision.recordings, Draws::ShadowVariantToSubmit(commit, latchRun, revision.shape.shadow->shapes, active));
			}
			if (cpuFrame)
				Direct::ShadowCommitted({ revisionShape, resources, &adopted, directViews, in.sunEntryProcesses });
			owners.Seal(impl->scene.get());
			{
				DCLF_ZONE("CS.DCLF.ShadowInputs.Log");
				Draws::LogShadowEpoch(commit);
			}
			TracyCZoneEnd(shadowViewsZone); }, owners.Handle());
		// This one ran out of published copies, which the runtime notes.
		if (!ok)
			return notReady(ShadowNotReady::Epoch);
		engine.NoteShadowEpochDrawn(*ahead, modeUsed, shadowStats);
		return mapsDrawn;
	}

	std::array<bool, kShadowModeCount> ShadowEngine::FrameModes() const
	{
		std::array<bool, kShadowModeCount> modes{};
		for (const auto& view : pendingViews) {
			modes[view.modeIndex] = true;
			// The shadow pipelines are built for the engine shadow map's format, fixed at setup.
			if (view.dsvFormat != DXGI_FORMAT_UNKNOWN && pipelineShadowFormat != DXGI_FORMAT_UNKNOWN && view.dsvFormat != pipelineShadowFormat)
				IndirectDraws::NoteInputChanged(fmt::format("a shadow view draws into depth format {}, not the shadow pipelines' declared {}", static_cast<int>(view.dsvFormat),
					static_cast<int>(pipelineShadowFormat)));
		}
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			modes[OcclusionModeOf(v)] = Extensions::OcclusionOn(v) && occlusion[v].view.rasterState && occlusion[v].dsvFormat != DXGI_FORMAT_UNKNOWN;
		return modes;
	}

	void ShadowEngine::NoteShadowEpochDrawn(const ShadowPayload& a_payload, const std::array<bool, kShadowModeCount>& a_modeUsed,
		IndirectDraws::ShadowStats& a_stats)
	{
		const auto& payload = a_payload;
		const auto& modeUsed = a_modeUsed;
		auto& epochStats = a_stats;
		epochStats.viewsDrawn += static_cast<std::uint32_t>(pendingViews.size());
		for (std::uint32_t m = 0; m < kFirstOcclusionMode && m < epochStats.casters.size(); ++m)
			if (modeUsed[m])
				epochStats.casters[m] = static_cast<std::uint32_t>(payload.ModeInputs(m));
		epochStats.setWaiting += payload.setWaiting;
		if (epochStats.setWaitingFirst.empty())
			epochStats.setWaitingFirst = payload.setWaitingFirst;
		for (const auto& view : pendingViews)
			drawnSlices[view.targetIndex] |= view.slice < 64 ? 1ull << view.slice : 0;
		pendingViews.clear();
	}

	void ShadowEngine::PostTextureFlip()
	{
		// The frame's capture, since the engine's index flips while a build runs.
		const auto& vanilla = FrameGlobals::Current().material.vanilla;
		postedTextureFlip.store(vanilla.textureFlips << 1 | (vanilla.textureTransformBuffer & 1u), std::memory_order_relaxed);
	}

	ShadowCommitInputs ShadowEngine::PrepareShadowCommit()
	{
		DCLF_ZONE("CS.DCLF.PrepareShadowCommit");
		ShadowCommitInputs in;
		Api::SunEntryPlanesSink entryPlanes(in.sunEntryProcesses);
		Api::SampleSunEntryPlanes(entryPlanes);
		if (auto* csState = globals::state) {
			const auto* shared = reinterpret_cast<const std::byte*>(&csState->lastSharedData);
			in.sharedData.assign(shared, shared + sizeof(State::SharedDataCB));
			if (!csState->lastFeatureData.empty()) {
				const auto* feature = reinterpret_cast<const std::byte*>(csState->lastFeatureData.data());
				in.featureData.assign(feature, feature + csState->lastFeatureData.size());
			}
		}
		return in;
	}

	void ShadowEngine::ResetIdleShadowPayloads()
	{
		for (auto& payload : shadowPayloadPool)
			if (Util::SoleOwner(payload))
				payload->Reset();
	}

	std::shared_ptr<ShadowPayload> ShadowEngine::AcquireShadowPayload()
	{
		// So they keep nothing alive.
		ResetIdleShadowPayloads();
		for (auto& payload : shadowPayloadPool)
			if (Util::SoleOwner(payload))
				return payload;
		return shadowPayloadPool.emplace_back(std::make_shared<ShadowPayload>());
	}
}
