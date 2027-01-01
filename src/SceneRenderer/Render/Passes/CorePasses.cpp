// Core's passes, which the schedule names by key: core.* for the main view, diag.* for the diagnostics' anchors. Each make is both its
// pass's condition and its factory.

#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"

#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValuesScatter.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Passes/IndexPoolPass.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"
#include "SceneRenderer/Render/Readback/CountReadback.h"

namespace SceneRenderer::Draws
{
	namespace
	{
		/** @brief The observers' passes, appended in the epoch's place. */
		void EmitDiagnostics(const Api::PassContext& a_context, Api::PassOut& a_out)
		{
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::MainGraphPasses{ a_context.Main(), a_context.epoch, a_out.Descs() });
		}

		/** @brief When Diagnostics installed it. */
		void EmitObjectPicture(const Api::PassContext& a_context, Api::PassOut& a_out)
		{
			if (DCLF::Diagnostics::objectPicture.emit)
				DCLF::Diagnostics::objectPicture.emit(a_context, a_out);
		}

		// Each epoch's first pass copies the commit's latched values, and its declared targets tell the commit what it may latch. A host epoch
		// also copies its hosted views' lists.
		std::shared_ptr<org::RenderPass> LatchedCopies(const Api::PassContext& a_context)
		{
			const auto& resources = a_context.Main();
			std::vector<ViewBuild> hosted;
			std::vector<ViewKind> views;
			for (const auto& view : a_context.hosted) {
				hosted.push_back(*a_context.build->ViewOf(view.get()));
				views.push_back(view->traits->kind);
			}
			return MakeLatchedCopiesPass(a_context.Conditions(), [resources = resources, hosted = std::move(hosted)] {
					auto targets = MainLatchedTargets(*resources);
					for (const auto& view : hosted) {
						const auto viewTargets = ViewLatchedTargets(view, *resources->scene);
						targets.insert(targets.end(), viewTargets.begin(), viewTargets.end());
					}
					return targets; }, [segment = a_context.segment, views = std::move(views)](const org::PassPrepareContext& a_preparation) {
					const auto frame = CurrentFrame(a_preparation, segment);
					if (!frame)
						return LatchedSource{};
					LatchedSource source{ frame, std::span(&frame->latched, 1) };
					if (const auto* shapes = views.empty() ? nullptr : RevisionShapesOf(a_preparation))
						for (const auto view : views) {
							auto& out = source.groups.emplace_back();
							if (const auto& viewFrame = shapes->views[ViewIndex(view)])
								out = { viewFrame, viewFrame->latched };
						}
					return source; }, &resources->latchedTargets);
		}

		std::shared_ptr<org::RenderPass> BuildDraws(const Api::PassContext& a_context)
		{
			return MakeBuildDrawsPass(a_context.Main(), a_context.Conditions(), a_context.segment);
		}

		std::shared_ptr<org::RenderPass> MemberQueries(const Api::PassContext& a_context)
		{
			return MakeMemberQueriesPass(a_context.Main(), a_context.segment);
		}

		// Before the draws read them. The depth variant without the index pool records nothing.
		std::shared_ptr<org::RenderPass> IndexPoolCopies(const Api::PassContext& a_context)
		{
			const auto& resources = a_context.Main();
			return MakeIndexPoolPass(resources->pool, [main = resources](const org::PassPrepareContext& a_preparation) {
				if (const auto* shapes = RevisionShapesOf(a_preparation); shapes && shapes->depthWithoutIndexPool)
					return IndexPoolLatch{};
				const auto frame = CurrentFrame(a_preparation, RenderGraphRuntime::Segment::ZPrepass);
				return IndexPoolLatch{ frame ? frame->latch : nullptr, frame ? frame->latchLayout.PoolOffset() : 0u };
			});
		}

		// Phase 1 culls against last frame's HZB, which misses what just came out from behind an occluder. Phase 2 retests its rejects against
		// the rebuilt one.
		std::shared_ptr<org::RenderPass> BuildDrawsPhaseTwo(const Api::PassContext& a_context)
		{
			return a_context.PhaseTwo() ? MakeBuildDrawsPass(a_context.Main(), a_context.Conditions(), a_context.segment, 2) : nullptr;
		}

		// Once both phases' verdicts are final.
		bool VisibilityEventsReady(const Resources& a_resources)
		{
			const auto& sceneBuffers = *a_resources.scene;
			return sceneBuffers.visibilityEventsProgram && sceneBuffers.visibilityReadback && Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, sceneBuffers) &&
			       a_resources.frustum;
		}

		std::shared_ptr<org::RenderPass> VisibilityEvents(const Api::PassContext& a_context)
		{
			const auto& resources = a_context.Main();
			return VisibilityEventsReady(*resources) ? MakeVisibilityEventsPass(resources) : nullptr;
		}

		std::shared_ptr<org::RenderPass> VisibilityEventsCopy(const Api::PassContext& a_context)
		{
			const auto& resources = a_context.Main();
			return VisibilityEventsReady(*resources) ? MakeEventReadbackPass(resources->scene, resources->scene->visibilityEvents, resources->scene->visibilityReadback->list) : nullptr;
		}

		std::shared_ptr<org::RenderPass> DecalSort(const Api::PassContext& a_context) { return MakeDecalSortPass(a_context.Main()); }

		std::shared_ptr<org::RenderPass> CountsCopy(const Api::PassContext& a_context)
		{
			const auto& main = *a_context.Main();
			return main.countReadback->MakePass(main.count);
		}

		constexpr Api::PassDef kCorePasses[] = {
			// First in the shadow and depth epochs. The frame's first committed one copies.
			{ .key = "shadows.frame-values-scatter", .passName = "cs.dclf.shadow.frame-values-scatter", .make = &FrameValuesScatter::MakePass, .cpuPipeline = true },
			{ .key = "core.z.frame-values-scatter", .passName = "cs.dclf.z.frame-values-scatter", .make = &FrameValuesScatter::MakePass, .cpuPipeline = true },
			{ .key = "core.z.latched-copies", .passName = "cs.dclf.z.latched-copies", .kind = PassKind::Copy, .make = &LatchedCopies, .cpuPipeline = true },
			{ .key = "core.latched-copies", .passName = "cs.dclf.latched-copies", .kind = PassKind::Copy, .make = &LatchedCopies, .cpuPipeline = true },
			{ .key = "core.z.portal-queries", .passName = "cs.dclf.z.member-portal-queries", .make = &MemberQueries },
			{ .key = "core.z.build-draws", .passName = "cs.dclf.z.build-draws", .make = &BuildDraws },
			{ .key = "core.build-draws", .passName = "cs.dclf.build-draws", .make = &BuildDraws },
			{ .key = "core.z.index-pool", .passName = "cs.dclf.z.index-pool", .make = &IndexPoolCopies, .cpuPipeline = true },
			{ .key = "core.build-draws-phase2", .passName = "cs.dclf.build-draws-phase2", .make = &BuildDrawsPhaseTwo },
			{ .key = "core.z.visibility-events", .passName = "cs.dclf.z.visibility-events", .make = &VisibilityEvents },
			{ .key = "core.z.visibility-readback", .passName = "cs.dclf.z.visibility-readback", .kind = PassKind::Copy, .make = &VisibilityEventsCopy },
			{ .key = "core.forward-sort", .passName = "cs.dclf.forward-sort", .make = &DecalSort },
			{ .key = "core.count-readback", .passName = "cs.dclf.count-readback", .kind = PassKind::Copy, .make = &CountsCopy },
			{ .key = "diag.after-colour", .emit = &EmitDiagnostics },
			{ .key = "diag.object-picture", .emit = &EmitObjectPicture },
		};
	}

	void RegisterCorePasses()
	{
		for (const auto& pass : kCorePasses)
			RegisterPassDef(pass, "Core");
		for (const auto& pass : ViewPassDefs())
			RegisterPassDef(pass, "Core");
		for (const auto& pass : Direct::SitePassDefs())
			RegisterPassDef(pass, "Core");
	}
}
