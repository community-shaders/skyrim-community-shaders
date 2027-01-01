// Each depth commit publishes the frame's encoding into an immutable pooled backing. Every execution that reads it keeps it until the
// GPU is done. Also holds the member batch.

#include "SceneRenderer/Render/Resources/Helpers.h"

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBatch.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/Retirement.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBufferSet.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"

#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <ORGModuleServices/PublishedWords.h>

#include <bit>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Features::Portals
{
	namespace
	{
		constexpr const char* kProgramsName = "cs.dclf.portal-programs";
		constexpr const char* kStandInName = "cs.dclf.portal-programs.stand-in";

		/** @brief An immutable published encoding. */
		struct Publication
		{
			std::shared_ptr<const ::DCLF::Portals::DrawnWalk> walk;
			org::services::PublishedWords::Publication published;
		};

		/** @brief Render thread. The buffer is late-bound, so a reader on the compute queue waits for the upload that fills each version. */
		struct ProgramsScene
		{
			std::shared_ptr<Batch> members;
			org::services::PublishedWords programs;
			std::shared_ptr<const Publication> current;
			std::uint32_t frame = ~0u;  // the scene frame current was published for
		};

		Api::SceneResourcesId sceneId;  // install

		ProgramsScene* SceneOf(const Draws::SceneBuffers& a_scene)
		{
			return Extensions::SceneResourcesOf<ProgramsScene>(a_scene, sceneId);
		}

		std::shared_ptr<void> Setup(Api::SceneResourcesSetup& a_setup)
		{
			auto scene = std::make_shared<ProgramsScene>();
			scene->members = CreateBatch(a_setup, "cs.dclf.member-portal");
			auto pool = org::services::BackingPool::Create(PooledBackings::PerFrameHooks(), ::RenderGraph::Frame::Retirement::Clock(),
				{ .name = kProgramsName, .maxPerClass = 0, .spareFree = PooledBackings::PerFrameSpares() });
			scene->programs = { std::move(pool), a_setup.StructuredBuffer(1, 4, kStandInName), "cs.dclf.portal-programs.encoding" };
			a_setup.PerObject({ scene->members->queries, scene->members->results });
			return scene;
		}

		template <Api::CullBindingSlot Slot>
		void SelectMembers(Api::CullBindingSelect& a_select)
		{
			if (const auto* scene = SceneOf(a_select.scene)) {
				const auto& b = *scene->members;
				a_select.Versioned(Slot == Api::CullBindingSlot::MemberQueries ? b.queries : b.results);
			}
		}

		std::shared_ptr<const void> BatchSetup(const Api::PassSetup& a_setup)
		{
			return Extensions::SceneResourcesStateOf(a_setup.scene, sceneId);
		}
		std::shared_ptr<org::RenderPass> MemberBatch(const Api::PassContext& a_context)
		{
			const auto resources = a_context.Main();
			const auto* scene = SceneOf(*resources->scene);
			return scene ? MakeBatchPass(resources, scene->members, a_context.segment) : nullptr;
		}

		/** @brief The drawn walk's programs, or null without one. An unchanged encoding keeps the last publication. Render thread. */
		std::shared_ptr<const Publication> Publish(ProgramsScene& a_scene, Draws::CommitUploads& a_uploads)
		{
			auto drawn = ::DCLF::Portals::DrawnPrograms();
			if (History::Active())
				History::NoteView(drawn);
			if (!drawn)
				return nullptr;
			if (a_scene.current && (a_scene.current->walk == drawn || a_scene.current->walk->words == drawn->words))
				return a_scene.current;
			auto publication = std::make_shared<Publication>();
			publication->published = a_scene.programs.Publish(a_uploads, std::span<const std::uint32_t>(drawn->words));
			publication->walk = std::move(drawn);
			return publication;
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth)
				return;
			auto* scene = SceneOf(a_commit.scene);
			if (!scene)
				return;
			if (scene->frame != a_commit.frame) {
				scene->frame = a_commit.frame;
				// Nothing above catches a commit hook. Without a publication every reader takes the frustum alone, which draws more and hides
				// nothing, so a failed allocation is not fatal.
				try {
					scene->current = Publish(*scene, a_commit.uploads);
				} catch (const std::exception& e) {
					scene->current.reset();
					static std::uint64_t failed = 0;  // render thread
					if (std::has_single_bit(++failed))
						logger::error("[DCLF] portal programs not published at frame {}: {}. Occurrences: {}", a_commit.frame, e.what(), failed);
				}
			}
			if (scene->current)
				a_commit.executionOwners.push_back(scene->current);
		}

		void SelectPrograms(Api::CullBindingSelect& a_select)
		{
			const auto* scene = SceneOf(a_select.scene);
			if (!scene)
				return;
			a_select.Published(scene->programs.Versions());
			if (scene->current && scene->frame == a_select.frame)
				a_select.Index(scene->current->published.srv);
		}
	}

	void RegisterPrograms(Api::InstallContext& a_context)
	{
		sceneId = a_context.RegisterSceneResources({ .name = "portal-programs", .setup = &Setup });
		a_context.RegisterCullBinding({ .slot = Api::CullBindingSlot::MemberQueries, .name = "member-portal-queries", .select = &SelectMembers<Api::CullBindingSlot::MemberQueries> });
		a_context.RegisterCullBinding({ .slot = Api::CullBindingSlot::MemberResults, .name = "member-portal-results", .select = &SelectMembers<Api::CullBindingSlot::MemberResults> });
		a_context.RegisterPass({ .key = "portals.member-evaluate", .passName = "cs.dclf.z.member-portal-evaluate", .make = &MemberBatch, .setup = &BatchSetup });

		a_context.RegisterCommitHook({ .name = "portal-programs", .commit = &Commit });
		a_context.RegisterCullBinding({ .slot = Api::CullBindingSlot::Programs, .name = kProgramsName, .select = &SelectPrograms });
	}
}
