// The shadow and the depth commit upload root rows. The depth commit also feeds FadeStateCS and re-arms the write-back's readback.

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Tracy/Tracy.hpp>
#include <Tracy/TracyC.h>

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <algorithm>
#include <numeric>

namespace DCLF::Features::Fades
{
	namespace
	{
		// Once a frame, into fadeFrame.
		void SampleFadeInputs(const Draws::NamedVersions& a_adopted, Draws::CommitUploads& a_uploads, FadeScene& a_buffers)
		{
			auto& frame = a_buffers.fadeFrame;
			frame = FadeState::SampleFrame();
			// The ticket's animated batch, unless the CPU fade stage's kick took it this frame or a repeat already stepped it.
			auto batch = TakeAnimatedBatch();
			const AnimatedFadeInputs anim = batch ? batch->inputs : AnimatedFadeInputs{};
			std::copy_n(anim.eye, 3, frame.animEye);
			frame.animLodAdjust = anim.lodAdjust;
			frame.animCounter = anim.counter;
			frame.animDeltaTime = anim.deltaTime;
			static AnimatedStamps stamps;  // render thread, kept for its storage
			if (anim.valid)
				CountAnimatedRoots(batch->roots, stamps);
			else
				stamps.slots.clear(), stamps.counts.clear();
			TracyCZoneN(stampZone, "CS.DCLF.Fade.Stamp", true);
			TracyCZoneValue(stampZone, stamps.slots.size());
			static std::vector<std::uint32_t> stamped;  // render thread, kept for its storage
			stamped.clear();
			auto& animatedWords = a_buffers.fadeAnimatedMirror;
			const auto rootSlots = static_cast<std::uint32_t>(a_adopted.Of(a_buffers.fadeRoots).units);
			if (animatedWords.size() < rootSlots)
				animatedWords.resize(rootSlots, 0u);
			if (anim.valid) {
				const std::uint32_t sceneStep = Scene::FrameView::Get().SceneStep();
				for (std::size_t i = 0; i < stamps.slots.size(); ++i)
					if (const std::uint32_t root = stamps.slots[i]; root < rootSlots) {
						animatedWords[root] = FadeAnimatedWord(sceneStep, stamps.counts[i]);
						stamped.push_back(root);
					}
			}
			TracyCZoneEnd(stampZone);
			KeepAnimatedBatchForObserver(std::move(batch));
			// A version not filled yet gets the whole mirror.
			if (const auto& animated = a_adopted.Of(a_buffers.fadeAnimated); !a_buffers.fadeAnimatedFilled.Holds(animated)) {
				stamped.resize(std::min<std::size_t>(animatedWords.size(), animated.units));
				std::iota(stamped.begin(), stamped.end(), 0u);
				a_buffers.fadeAnimatedFilled.Filled(animated);
			}
			Draws::SendWordRuns(stamped, [&](std::uint32_t a_first, std::uint32_t a_count) {
				a_uploads(a_buffers.fadeAnimated, animatedWords.data() + a_first, std::size_t(a_count) * sizeof(std::uint32_t), std::uint64_t(a_first) * sizeof(std::uint32_t));
			});
		}

		/**
		 * @brief While the adopted step states are a version FadeStateCS has not stepped (after a growth, contents undefined), it carries each root's
		 * state from the states it last published. This returns their SRV, or 0. The version it writes is held until it writes that parity
		 * again (FadeStatesReadCarry). A repeat commit of the render gets the same answer.
		 */
		std::uint32_t CarryStates(const Draws::NamedVersions& a_adopted, FadeScene& a_scene, std::uint64_t a_render)
		{
			const auto steps = a_adopted.Of(a_scene.fadeStates).serial;
			if (a_scene.fadeStatesCarryRender != a_render) {
				a_scene.fadeStatesCarryRender = a_render;
				Draws::LetGo(a_scene.fadeStatesCarry);
				if (const auto& lastWritten = a_scene.fadeStatesWritten[a_scene.fadeStatesLastSlot]; lastWritten.version && a_scene.fadeStatesStepped != steps)
					a_scene.fadeStatesCarry = lastWritten;
			}
			// With no roots the dispatch writes nothing.
			if (a_scene.fadeRootCount) {
				const std::uint32_t slot = static_cast<std::uint32_t>(a_render & 1);
				const auto& out = a_adopted.Of(a_scene.fadeStatesOut[slot]);
				if (auto& written = a_scene.fadeStatesWritten[slot]; written.serial != out.serial) {
					Draws::LetGo(written);
					written = out;
				}
				a_scene.fadeStatesLastSlot = slot;
				a_scene.fadeStatesStepped = steps;
			}
			return a_scene.fadeStatesCarry.version ? a_scene.fadeStatesCarry.srvIndex : 0u;
		}

		/**
		 * @brief Uploads the static rows the sealed version is missing. They must land before the first epoch that culls the new publication: a row
		 * still naming the slot's previous root matches that root's state, and the draws would take its fade.
		 */
		void UploadFadeRootRows(const Draws::NamedVersions& a_sealed, const SceneTables& a_tables, FadeScene& a_scene, Draws::CommitUploads& a_uploads)
		{
			const auto list = Extensions::RootListOf(a_tables);
			const auto* family = Draws::RootFamilyOf(a_tables);
			const std::uint64_t current = list.contentEpoch;
			const auto& roots = a_sealed.Of(a_scene.fadeRoots);
			const std::uint64_t contentEpoch = a_scene.FadeRootsContentEpoch(a_sealed);
			if (contentEpoch != current && list.rows.size() <= roots.units) {
				const auto* rows = list.rows.data();
				if (family)
					family->Journal().Take().ForEachRun(contentEpoch, list.rows.size(), [&](std::uint64_t a_first, std::uint64_t a_count) {
						a_uploads(a_scene.fadeRoots, rows + a_first, static_cast<std::size_t>(a_count * sizeof(FadeRootStatic)), a_first * sizeof(FadeRootStatic));
					});
				a_scene.fadeRootsFilled.Filled(roots, current);
			}
			a_scene.fadeRootCount = a_scene.FadeRootsContentEpoch(a_sealed) == current ? static_cast<std::uint32_t>(list.rows.size()) : 0u;
			Extensions::TableFamilySent(Api::RootStatesFamily(), a_scene.FadeRootsContentEpoch(a_sealed));
		}

		void UploadFadeFrame(const Draws::NamedVersions& a_sealed, FadeScene& a_scene, Draws::CommitUploads& a_uploads)
		{
			a_scene.fadeFrame.rootCount = a_scene.fadeRootCount;
			a_scene.fadeFrame.sceneFrame = a_scene.fadeFrameNumber;
			const std::uint64_t render = Scene::FrameView::Get().RenderSerial();
			a_scene.fadeFrame.outSlot = static_cast<std::uint32_t>(render & 1);
			a_scene.fadeFrame.carryIndex = CarryStates(a_sealed, a_scene, render);
			a_uploads(a_scene.fadeFrameBuffer, &a_scene.fadeFrame, sizeof(FadeFrame), 0);
		}

		void UploadFadeRootPrograms(const Draws::NamedVersions& a_adopted, Draws::CommitUploads& a_uploads, FadeScene& a_buffers)
		{
			auto programs = JudgedRootPrograms(Scene::FrameView::Get().GetTables());
			const auto& version = a_adopted.Of(a_buffers.fadeRootPrograms);
			auto& sent = a_buffers.fadeRootProgramsSent;
			const bool holds = a_buffers.fadeRootProgramsFilled.Holds(version);
			if ((holds && sent == programs) || programs->size() > version.units)
				return;
			const std::size_t known = holds && sent ? sent->size() : 0;
			std::vector<std::uint32_t> differing;
			for (std::size_t root = 0; root < programs->size(); ++root)
				if (root >= known || (*sent)[root] != (*programs)[root])
					differing.push_back(static_cast<std::uint32_t>(root));
			Draws::SendWordRuns(differing, [&](std::uint32_t a_first, std::uint32_t a_count) {
				a_uploads(a_buffers.fadeRootPrograms, programs->data() + a_first, std::size_t(a_count) * sizeof(std::uint32_t), std::uint64_t(a_first) * sizeof(std::uint32_t));
			});
			sent = std::move(programs);
			a_buffers.fadeRootProgramsFilled.Filled(version);
		}

		/** @brief Harvests the region's last events, then resets the list and arms the region again. */
		void ArmFadeReadback(FadeScene& a_scene, Draws::CommitUploads& a_uploads)
		{
			if (!a_scene.fadeWriteBack || !a_scene.fadeEvents)
				return;
			auto& writeBack = *a_scene.fadeWriteBack;
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			// If the armed run's epoch did not run, FadeStateCS reported nothing, and the next run reports those changes.
			const auto commit = writeBack.list->CommitList(org::host::CurrentRun(*host), [&](const org::RunReadback::ListRead& a_read) {
				if (const auto frame = writeBack.armed.Take(a_read.region))
					writeBack.Harvest(*frame, a_read);
			});
			const std::uint32_t frameSlot = commit.region;
			if (frameSlot >= writeBack.armed.Size())
				return;
			const std::uint32_t header[kFadeEventHeaderWords]{ 0u, commit.stamp, 0u, 0u };
			a_uploads(a_scene.fadeEvents, header, sizeof(header), 0);
			writeBack.armed.Arm(frameSlot, Scene::FrameView::Get().SceneStep());
		}

		void CommitFadeRoots(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind == Api::CommitKind::Colour)
				return;
			auto* fades = SceneOf(a_commit.scene);
			if (!fades)
				return;
			const auto& adopted = a_commit.adopted;
			auto& uploads = a_commit.uploads;
			auto& buffers = *fades;
			{
				ZoneScopedN("CS.DCLF.Fade.UploadRoots");
				UploadFadeRootRows(adopted, a_commit.tables, buffers, uploads);
			}
			if (a_commit.kind != Api::CommitKind::Depth)
				return;
			if (buffers.fadeFrameNumber != a_commit.frame) {
				ZoneScopedN("CS.DCLF.Fade.SampleInputs");
				SampleFadeInputs(adopted, uploads, buffers);
				buffers.fadeFrameNumber = a_commit.frame;
			}
			UploadFadeFrame(adopted, buffers, uploads);
			{
				ZoneScopedN("CS.DCLF.Fade.ArmReadback");
				ArmFadeReadback(buffers, uploads);
			}
			ZoneScopedN("CS.DCLF.Fade.UploadPrograms");
			UploadFadeRootPrograms(adopted, uploads, buffers);
		}
	}

	void RegisterCommit(Api::InstallContext& a_context)
	{
		// Must run after every other feature's hook, including Portals', which sends the programs.
		a_context.RegisterCommitHook({ .name = "fade roots", .commit = &CommitFadeRoots });
	}
}
