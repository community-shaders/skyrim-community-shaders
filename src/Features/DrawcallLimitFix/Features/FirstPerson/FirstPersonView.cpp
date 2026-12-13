// The first-person view's per-frame setup and its view callbacks. Render thread.
//
// The skeleton's members draw with the camera the engine sets up for first person (FUN_1414cb020), in world space.
// The engine moves the root to the origin around its own draws (FUN_1414ce9d0). DCLF never reads the skeleton then,
// because FrameValues takes its rows and palettes at the frame's start.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Views.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Render/Epochs/GraphConditions.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/SceneSet.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Tables.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Core/Runtime/KeptState.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "RenderGraph/Engine/Targets/EngineTargetSet.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		// Recomputes Main::Draw's first-person flag (cVar23, AE 0x1406444b0). The root's bit is the update's snapshot's, taken before
		// the water update hides the root (native runs that update in the capture). The camera check reads the current state at
		// PlayerCamera +0x28, not the free camera at +0xD0. Game half.
		bool FirstPersonLatch()
		{
			bool latch = false;
			const auto& snapshot = Snapshot::Building();
			if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()); player && snapshot && snapshot->firstPersonShown)
				if (const auto* root = player->Get3D(true); root && root != player->Get3D(false)) {
					auto* ui = CS_ENGINE_READ(UI, CapturePoint, RE::UI::GetSingleton());
					const auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
					const bool mainMenu = ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
					const bool freeCamera = camera && camera->IsCurrentState(RE::CameraState::kFree, RE::CameraState::kFree);
					latch = !mainMenu && camera && !freeCamera;
				}
			return latch;
		}

		// The colour targets are kMAIN and the motion vectors, as FUN_1414cb6d0 binds them. The depth is kPOST_ZPREPASS_COPY's DSV
		// format from CS's target set, not the renderer's table, which a resize rewrites. Returns true when they changed.
		bool CaptureFirstPersonTargets(const TargetFormats& a_formats)
		{
			namespace Targets = RenderGraph::Engine::Targets;
			const auto depth = Targets::ViewFormat(Targets::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY, Targets::View::Dsv));
			if (a_formats.colorCount < 2 || depth == DXGI_FORMAT_UNKNOWN)
				return false;
			ForwardTargets targets;
			targets.colour = a_formats.colors[0];
			targets.colour2 = a_formats.colors[1];
			targets.depth = depth;
			return IndirectDraws::Get().SetViewTargets(kView, targets);
		}

		/** @brief The object slots of the skeleton's geometry, kept between updates (game thread only). */
		struct SkeletonSlots
		{
			std::shared_ptr<const std::vector<const RE::NiAVObject*>> geometry;  // the membership the slots were found for
			LogCursor changes;                                                   // tables.changeLog
			std::vector<std::uint32_t> slots;
		} skeletonSlots;

		/** @brief What the game half's frame start took, for the render half's (a ticket part). */
		struct GamePart
		{
			bool latch = false;
			std::vector<std::uint8_t> slotsWanted;
			std::uint32_t forwardMembersNow = 0;
		};

		// Game thread: BeginGameFrame's part until the ticket takes it.
		std::shared_ptr<const GamePart> pendingPart;

		/** @brief Brings skeletonSlots up to the skeleton's membership and the objects' slots. */
		void UpdateSkeletonSlots(const SceneTables& a_tables)
		{
			auto& kept = skeletonSlots;
			const auto& geometry = FrameGlobals::Current().firstPersonGeometry;
			const auto holds = [&](std::uint32_t a_slot) {
				return a_slot < a_tables.objectGeometry.size() && a_tables.objectGeometry[a_slot] &&
				       std::ranges::binary_search(*geometry, static_cast<const RE::NiAVObject*>(static_cast<const void*>(a_tables.objectGeometry[a_slot])));
			};
			const bool follows = kept.changes.Continues(a_tables.changeLog, 0u);
			if (!follows)
				kept.changes.Restart(0u);
			if (!follows || kept.geometry != geometry) {
				kept.geometry = geometry;
				kept.slots.clear();
				for (std::uint32_t o = 0; geometry && !geometry->empty() && o < a_tables.objects.size(); ++o)
					if (holds(o))
						kept.slots.push_back(o);
			} else if (geometry && !geometry->empty()) {
				for (const auto& change : kept.changes.Unread(a_tables.changeLog)) {
					if (!(change.causes & kChangeGeometry))
						continue;
					const auto listed = std::ranges::find(kept.slots, change.slot);
					if (!holds(change.slot)) {
						if (listed != kept.slots.end())
							kept.slots.erase(listed);
					} else if (listed == kept.slots.end())
						kept.slots.push_back(change.slot);
				}
			}
			kept.changes.Advance(a_tables.changeLog);
		}

		/** @brief The pipelines the skeleton's members draw with, and how many of them the view draws in its forward part. */
		void TakeSkeletonPipelines(const SceneTables& a_tables, GamePart& a_part)
		{
			a_part.slotsWanted.assign(a_tables.pipelines.size(), 0);
			const auto claims = Scene::FrameView::Get().FrameClaims();
			for (const std::uint32_t o : skeletonSlots.slots) {
				const auto& object = a_tables.objects[o];
				if ((object.flags & kObjectFree) || object.pipelineIndex >= a_part.slotsWanted.size())
					continue;
				a_part.slotsWanted[object.pipelineIndex] = 1;
				if ((object.flags & kObjectForward) && claims && (claims->PhasesOf(a_tables.objectGeometry[o]) & kSetFirstPerson))
					++a_part.forwardMembersNow;
			}
		}
	}

	void BeginGameFrame(const Api::ViewPointContext& a_context)
	{
		DCLF_ZONE("CS.DCLF.BeginFirstPersonGameFrame");
		pendingPart = nullptr;
		if (!Extensions::ViewRegistered(kView))
			return;
		auto part = std::make_shared<GamePart>();
		part->latch = FirstPersonLatch();
		UpdateSkeletonSlots(*a_context.tables);
		TakeSkeletonPipelines(*a_context.tables, *part);
		pendingPart = std::move(part);
	}

	std::shared_ptr<const void> TakeTicketPart()
	{
		return std::exchange(pendingPart, nullptr);
	}

	void BeginFrame(const Api::ViewPointContext& a_context)
	{
		DCLF_ZONE("CS.DCLF.BeginFirstPersonFrame");
		auto& draws = IndirectDraws::Get();
		const auto* formats = draws.MainTargetFormats();
		if (!formats)
			return;
		auto& f = FrameState();
		const std::uint32_t frame = a_context.frame;
		const bool on = Extensions::ViewRegistered(kView);
		f.latch = false;
		f.latchFrame = frame;
		// The ticket's game part: every render of the ticket draws from it.
		const auto* part = static_cast<const GamePart*>(TicketPartOf(TicketPart::FirstPerson));
		if (!on || !part)
			return;
		++f.frames;
		f.latch = part->latch;
		f.latched += f.latch ? 1 : 0;
		const auto& state = *draws.ViewState(kView);
		if (CaptureFirstPersonTargets(*formats)) {
			draws.PostViewInputs();
			logger::info("[DCLF] first-person targets: colour {}, motion vectors {}, depth {}", static_cast<int>(state.targets.colour), static_cast<int>(state.targets.colour2),
				static_cast<int>(state.targets.depth));
		}
		if (state.targets.colour == DXGI_FORMAT_UNKNOWN)
			return;
		DrawPipelines::Get().SetViewForwardTargets(Api::EngineView::FirstPerson, state.targets);
		const auto* catalog = a_context.catalog;
		const auto& tables = *a_context.tables;
		// The main set's forward pipelines can draw here only when this pass's depth format matches the main pass's.
		const bool forwardCompatible = formats->depth != DXGI_FORMAT_UNKNOWN && formats->depth == state.targets.depth;
		if (draws.ExchangeViewForwardCompatible(kView, forwardCompatible) != forwardCompatible)
			logger::info("[DCLF] first-person forward part: the main depth format {} and kPOST_ZPREPASS_COPY's {}: {}", static_cast<int>(formats->depth),
				static_cast<int>(state.targets.depth), forwardCompatible ? "drawn by DCLF" : "the engine's");
		f.forwardMembers += part->forwardMembersNow;
		// A slot table that grew since the game half wants none of its new slots yet.
		std::vector<std::uint8_t> wanted = part->slotsWanted;
		wanted.resize(tables.pipelines.size(), 0);
		const auto pipelines = draws.ResolveViewPipelines(kView, tables, catalog, wanted);
		f.slots = pipelines.slots;
		f.pipelinesReady = pipelines.ready;
		if (draws.SetUpView(kView))
			draws.ImportViewTarget(kView);
	}

	bool Covered(const Api::ViewCoverage& a_coverage)
	{
		const auto& f = FrameState();
		const auto& c = a_coverage;
		return c.main && c.on && f.latch && f.latchFrame == c.frame && c.epochsCovered && c.targetImported && !c.rebuildPending && c.mainResourcesCurrent &&
		       !c.rebuildRequested;
	}

	void CaptureRoot(Api::ViewRootCapture& a_capture)
	{
		// The first-person skeleton (PlayerCharacter +0x8F8) has no parent. Both roots are inputs so the category signature notices a swap.
		if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton())) {
			auto* firstPerson = player->Get3D(true);
			const auto* thirdPerson = player->Get3D(false);
			a_capture.inputs = { firstPerson, thirdPerson };
			a_capture.inputCount = 2;
			if (firstPerson && firstPerson != thirdPerson)
				a_capture.root = firstPerson->AsNode();
		}
	}

	void CullHiddenSkeleton(Api::CullHiddenNodes& a_nodes)
	{
		// Main::Draw (AE 0x1406444b0) keeps the skeleton hidden for every view except its own first-person draw.
		if (auto* player = CS_ENGINE_READ(Player, RecordTime, RE::PlayerCharacter::GetSingleton())) {
			const RE::NiAVObject* thirdPerson = player->Get3D(false);
			const RE::NiAVObject* firstPerson = player->Get3D(true);
			if (firstPerson && firstPerson != thirdPerson)
				a_nodes.Add(firstPerson);
		}
	}
}
