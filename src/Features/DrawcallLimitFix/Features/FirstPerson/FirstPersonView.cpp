// The skeleton's members draw in world space with the camera the engine sets up for first person (AE 107123). The engine moves the root to
// the origin around its own draws (AE 107150), but FrameValues takes the rows and palettes at the frame's start. Render thread.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Utils/Zones.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/RenderScene.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include <algorithm>
#include <format>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		// As BSFadeNode::OnVisible. Camera mods hide the arms by storing 0 into the root's amount. LOD type 6 is not culled by its fade.
		bool RootFadedOut(RE::NiAVObject& a_root)
		{
			auto* node = a_root.AsFadeNode();
			return node && SceneRenderer::Engine::At<float>(node, 0x100) == 0.0f && (SceneRenderer::Engine::At<std::uint8_t>(node, 0x153) & 0xF) != 6;
		}

		/** @brief Whether the frame shows a first-person skeleton of its own. Game half. */
		bool FirstPersonLatch()
		{
			const auto& snapshot = Snapshot::Building();
			auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
			if (!player || !snapshot || !RenderGraph::Engine::Native::Scene::ShowsFirstPerson(*player, *snapshot))
				return false;
			auto* root = player->Get3D(true);
			return root && root != player->Get3D(false) && !RootFadedOut(*root);
		}

		// As the engine binds them (AE 107129): kMAIN, the motion vectors and kPOST_ZPREPASS_COPY, whose format is CS's target set's, since a resize
		// rewrites the renderer's table. True when they changed.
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
			return IndirectDraws::Get().SetViewTargets(gView, targets);
		}

		/** @brief Kept between updates. Game thread. */
		struct SkeletonSlots
		{
			std::shared_ptr<const std::vector<const RE::NiAVObject*>> geometry;  // the membership the slots were found for
			LogCursor changes;                                                   // tables.changeLog
			std::vector<std::uint32_t> slots;
		} skeletonSlots;

		/** @brief A ticket part. */
		struct GamePart
		{
			bool latch = false;
			std::vector<std::uint8_t> slotsWanted;
		};

		// Game thread, until the ticket takes it.
		std::shared_ptr<const GamePart> pendingPart;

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

		/** @brief The members' pipelines. */
		void TakeSkeletonPipelines(const SceneTables& a_tables, GamePart& a_part)
		{
			a_part.slotsWanted.assign(a_tables.pipelines.size(), 0);
			for (const std::uint32_t o : skeletonSlots.slots) {
				const auto& object = a_tables.objects[o];
				if ((object.flags & kObjectFree) || object.pipelineIndex >= a_part.slotsWanted.size())
					continue;
				a_part.slotsWanted[object.pipelineIndex] = 1;
			}
		}
	}

	void BeginGameFrame(const Api::ViewPointContext& a_context)
	{
		DCLF_ZONE("CS.DCLF.BeginFirstPersonGameFrame");
		pendingPart = nullptr;
		if (!Extensions::ViewRegistered(gView))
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
		const bool on = Extensions::ViewRegistered(gView);
		f.latch = false;
		f.latchFrame = frame;
		f.depthMissed = "no main depth commit";
		const auto* part = static_cast<const GamePart*>(TicketPartOf(TicketPart::FirstPerson));
		if (!on || !part)
			return;
		f.latch = part->latch;
		f.frames += f.latch ? 1 : 0;
		const auto& state = *draws.ViewState(gView);
		if (CaptureFirstPersonTargets(*formats)) {
			draws.PostViewInputs();
			logger::info("[DCLF] first-person targets: colour {}, motion vectors {}, depth {}", static_cast<int>(state.targets.colour), static_cast<int>(state.targets.colour2),
				static_cast<int>(state.targets.depth));
		}
		if (state.targets.colour == DXGI_FORMAT_UNKNOWN)
			return;
		DrawPipelines::Get().SetViewForwardTargets(gView, state.targets);
		const auto* catalog = a_context.catalog;
		const auto& tables = *a_context.tables;
		if (formats->depth != state.targets.depth)
			::RenderGraph::Fatal("first person", std::format("the main depth is drawn in format {} and kPOST_ZPREPASS_COPY in {}", static_cast<int>(formats->depth), static_cast<int>(state.targets.depth)));
		// The slot table may have grown since the game half.
		std::vector<std::uint8_t> wanted = part->slotsWanted;
		wanted.resize(tables.pipelines.size(), 0);
		draws.ResolveViewPipelines(gView, tables, catalog, wanted);
		if (draws.SetUpView(gView))
			draws.ImportViewTarget(gView);
	}

	bool Covered(const Api::ViewCoverage& a_coverage)
	{
		const auto& f = FrameState();
		const auto& c = a_coverage;
		return c.main && c.on && f.latch && f.latchFrame == c.frame && c.epochsCovered && c.targetImported && !c.rebuildPending && c.mainResourcesCurrent;
	}

	void CaptureRoot(Api::ViewRootCapture& a_capture)
	{
		// The skeleton (PlayerCharacter +0x8F8) has no parent. Both roots are inputs so the category signature notices a swap.
		if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
			auto* firstPerson = player->Get3D(true);
			const auto* thirdPerson = player->Get3D(false);
			a_capture.inputs = { firstPerson, thirdPerson };
			a_capture.inputCount = 2;
			if (firstPerson && firstPerson != thirdPerson)
				a_capture.root = firstPerson->AsNode();
		}
	}

	void CullPoint()
	{
		// As the first-person cull saw them, for the next frame's member chains.
		if (Extensions::ViewRegistered(gView))
			if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()))
				FrameGlobals::NoteFirstPersonCulled(player->Get3D(true));
	}

	void CullHiddenSkeleton(Api::CullHiddenNodes& a_nodes)
	{
		// Main::Draw (AE 36559) keeps the skeleton hidden but for its own first-person draw.
		if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
			const RE::NiAVObject* thirdPerson = player->Get3D(false);
			const RE::NiAVObject* firstPerson = player->Get3D(true);
			if (firstPerson && firstPerson != thirdPerson)
				a_nodes.Add(firstPerson);
		}
	}
}
