
#include "SceneRenderer/Render/LoadHold.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/SceneCoverage.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "Snapshot/Publication.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/GameThread.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SceneRenderer::LoadHold
{
	namespace
	{
		enum class HoldState : std::uint8_t
		{
			Idle,
			Closing,    // menu close kept, last loading screen iterations still present
			Holding,    // world frames run off screen
			Releasing,  // close on its way, menu open until the UI takes it
		};

		// The pass after the one that walked the load's cells joins the first frame's culls. Frame k's inputs are posted after frame k - 1's
		// culls, so a publication whose pass took them two frames later has seen the load. This is an ordering, not a wait.
		constexpr std::uint32_t kSettledFrames = 2;
		constexpr std::uint32_t kJoinFrames = 2;
		// No progress for this long ends the hold. There is no time cap, since a cold shader cache can build for minutes and a hold released
		// before the shadow epoch can record leaves the world without shadows.
		constexpr double kStallMs = 5000.0;
		// The same while builds are in flight. A cold build can take seconds.
		constexpr double kBuildStallMs = 30000.0;

		/**
		 * @brief The game side starts holds and numbers them, the render side ends them. The render side changes the state only while it is the
		 * one it judged, so it never ends a hold that began meanwhile.
		 */
		struct Now
		{
			std::uint32_t serial = 0;  // moves with every change by the game side
			HoldState state = HoldState::Idle;
			bool menu = false;         // the loading menu is kept open
			std::uint16_t unused = 0;  // no padding, which a compare would read
		};
		static_assert(sizeof(Now) == 8);
		std::atomic<Now> current{ Now{} };
		Now Current() { return current.load(std::memory_order_acquire); }
		/** @brief Any thread. Whether the loading menu's close is kept, or sent and not taken yet. */
		bool MenuKept()
		{
			const auto now = Current();
			return now.menu && now.state != HoldState::Idle;
		}

		/** @brief Published before the state that names it. */
		struct Start
		{
			std::uint32_t serial = 0;
			std::chrono::steady_clock::time_point since;
			std::uint64_t loadEpoch = 0;      // only its snapshots count
			std::uint64_t firstSequence = 0;  // SceneCapture::NextSequence at the world's first frame. What attaches later is not waited for
			const char* reentry = nullptr;    // null for a load's hold
		};
		org::async::PublishedValue<const Start> started;
		Start newest;  // game side

		// Game side: the menus that were open as the hold's load or camera cut began. Compared, never read, since a closed menu is freed.
		std::vector<const RE::IMenu*> menusBefore;
		// The hold that covers a menu which waits for the player, by its serial.
		std::atomic<std::uint32_t> coversMenu{ 0 };

		void NoteMenusBefore()
		{
			menusBefore.clear();
			if (auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton()))
				for (const auto& menu : ui->menuStack)
					menusBefore.push_back(menu.get());
		}

		/**
		 * @brief Main thread. Whether a menu that opened since the load waits for the player where only the hold hides it: below the kept loading menu,
		 * or anywhere while the presents are held. The game does not go on until the player has answered it.
		 */
		bool CoversWaitingMenu(const Now& a_now)
		{
			using Flag = RE::UI_MENU_FLAGS;
			auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			if (!ui)
				return false;
			return std::ranges::any_of(ui->menuStack, [&](const auto& a_menu) {
				// The HUD, the fader, the console and the loading menu are always loaded, and none of them asks the player anything.
				if (!a_menu || a_menu->menuFlags.any(Flag::kAlwaysOpen))
					return false;
				const bool hidden = !a_now.menu || a_menu->depthPriority.get() < RE::UI_DEPTH_PRIORITY::kLoadingMenu;
				const bool waits = a_menu->menuFlags.any(Flag::kPausesGame, Flag::kUsesMenuContext) || a_menu->inputContext.get() == RE::IMenu::Context::kMenuMode;
				return hidden && waits && !std::ranges::contains(menusBefore, a_menu.get());
			});
		}

		// Noted by the frame's draws until the frame end takes them. heldViews is by View.
		std::array<std::atomic<std::uint32_t>, 3> heldViews{};
		std::atomic<bool> lagNoted{ false };

		// The loading model is the Mist Menu's, so held frames keep drawing it until the hold ends.
		enum class MistEnd : std::uint8_t
		{
			None,
			FadeOut,
			Hide,
		};
		std::atomic<MistEnd> mistEndKept{ MistEnd::None };
		bool mistHideArg = false;
		void PostMistEnd();

		void StartHold(Start a_start, HoldState a_state, bool a_menu)
		{
			const Now next{ .serial = Current().serial + 1, .state = a_state, .menu = a_menu };
			a_start.serial = next.serial;
			newest = a_start;
			started.Publish(std::make_shared<const Start>(a_start));
			// The state first: the render side, ending the last hold, clears the mark and then looks for a new hold.
			current.store(next, std::memory_order_seq_cst);
		}

		/** @brief Render side. False when the game side changed the hold meanwhile. */
		bool MoveOn(Now a_from, HoldState a_state)
		{
			Now next = a_from;
			next.state = a_state;
			return current.compare_exchange_strong(a_from, next, std::memory_order_acq_rel);
		}

		// The rows of kWaits.
		constexpr std::size_t kWaitRows = 10;

		/** @brief Render side. */
		struct Hold
		{
			Start begun;
			std::chrono::steady_clock::time_point progress;
			std::chrono::steady_clock::time_point updated;                         // when a frame last counted
			std::uint32_t firstFrame = 0, lastScene = 0, frames = 0, settled = 0;  // frames: game updates under the hold
			bool mapSeen = false;
			std::uint32_t held = 0, heldOcclusion = 0, heldShadow = 0, heldReflection = 0;
			std::uint32_t best = ~0u;  // fewer than this is progress
			// The pool reuses claim objects, so compare by object and publication frame.
			const void* claims = nullptr;
			std::uint32_t claimsFrame = 0;
			bool heldThisFrame = false, lagThisFrame = false;
			struct Waited
			{
				std::uint32_t frames = 0, peak = 0;  // the frames the condition was unmet, and its highest count
			};
			std::array<Waited, kWaitRows> waited{};
			SceneCoverage::Result coverage;
			std::array<std::uint32_t, kSetWaitReasons> peakWaiting{}, waitedReasons{};
			std::uint64_t builds = 0;  // a change counts as progress, as for the next three
			std::uint32_t startupKeys = 0;
			std::uint64_t baseWindows = 0;
			std::uint64_t installed = 0;  // while none is the load's
			std::uint64_t variables = 0;  // the frame variables' change serial to be adopted, 0 until the rest settled
			bool closingLogged = false;
			// Frames that did not count, by the first reason.
			std::uint32_t skippedScene = 0, skippedSnapshot = 0, skippedRepeat = 0, skippedSub = 0, skippedEpoch = 0;
			std::uint64_t lastEpochSeen = 0;
			std::chrono::steady_clock::time_point lastStatus{};
		};
		Hold hold;

		// While a hold lasts, log what it waits on at most this often.
		constexpr double kHoldStatusMs = 10000.0;

		// The missing geometries a release names.
		constexpr std::size_t kMissingNamed = 12;

		bool MenuOpenInFrame()
		{
			const auto& frame = Snapshot::Current();
			return frame && frame->menus.loading;
		}

		/**
		 * @brief Main thread. Brings the references placed in two rooms into the world. A cell's attach queues them for the portal graph's
		 * always-render list, and the engine commits that queue in an update that the open loading menu stops. The commit takes the queue's
		 * own lock.
		 */
		void CommitSharedPieces()
		{
			using Commit = void (*)(RE::BSPortalGraph*);
			static REL::Relocation<Commit> commit{ REL::RelocationID(74417, 76141) };
			auto* sceneNode = CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[0];
			if (auto* graph = sceneNode ? sceneNode->GetRuntimeData().portalGraph : nullptr)
				commit(graph);
		}

		/** @brief Main thread. True when the menu's close is kept. */
		bool Begin()
		{
			const bool menu = Scene::FrameView::LoadingMenuOpen();
			if (!menu)
				CommitSharedPieces();
			// Without a menu the main thread renders next.
			StartHold({ .since = std::chrono::steady_clock::now(), .loadEpoch = Snapshot::LoadEpoch(), .firstSequence = SceneCapture::NextSequence() },
				menu ? HoldState::Closing : HoldState::Holding, menu);
			logger::info("[DCLF] load hold: started ({})", menu ? "the loading menu kept open" : "no loading menu: the presents held, the last frame stays on screen");
			return menu;
		}

		/** @brief Main thread. Ends a running hold, since the new load posts its own close. */
		void OnLoadBegin()
		{
			// The engine has just closed the menus, so what is still open is on its way out.
			NoteMenusBefore();
			// The new load shows the Mist Menu again.
			mistEndKept.store(MistEnd::None, std::memory_order_relaxed);
			const Now none{ .serial = Current().serial + 1 };
			if (current.exchange(none, std::memory_order_acq_rel).state == HoldState::Idle)
				return;
			logger::info("[DCLF] load hold: a load began during the hold, which ends ({:.0f} ms)", MillisecondsSince(newest.since));
		}

		std::string WaitingText(const ScenePublication* a_publication)
		{
			std::string text;
			if (a_publication)
				for (std::size_t why = 0; why < kSetWaitReasons; ++why)
					if (const auto count = a_publication->waiting[why])
						text += fmt::format("{}{} {}{}", text.empty() ? "" : ", ", kSetWaits[why].name, count, kSetWaits[why].transient ? "" : " (not waited for)");
			return text.empty() ? "none" : text;
		}

		/** @brief Whether a_publication's pass saw the load. Until then its waits say nothing, since the load's objects are not in its tables. */
		bool Fresh(const ScenePublication* a_publication)
		{
			return a_publication && a_publication->built && a_publication->commitFrame >= hold.firstFrame + kJoinFrames;
		}

		/** @brief Once a frame. Whether the claims are other ones than in the frame before. */
		bool ClaimsMoved()
		{
			const auto claims = Scene::FrameView::Get().FrameClaims();
			const bool same = claims && claims.get() == hold.claims && claims->frame == hold.claimsFrame;
			hold.claims = claims.get();
			hold.claimsFrame = claims ? claims->frame : 0u;
			return !same;
		}

		/** @brief Walks the world. */
		std::uint32_t MissingGeometries(const ScenePublication& a_publication)
		{
			if (!a_publication.tracked)
				return 1u;
			hold.coverage = SceneCoverage::Compare(*a_publication.tracked, hold.begun.firstSequence, kMissingNamed);
			return hold.coverage.missing;
		}

		/**
		 * @brief Render thread, once all else settled. Whether a revision the map's opening asked for is still to be adopted. An interior's map
		 * shows the sky, whose passes join with a revision, and the local map keeps one picture of the world, so nothing can join later.
		 */
		bool MapRevisionPending()
		{
			const auto& snapshot = Snapshot::Current();
			if (!hold.begun.reentry || !snapshot || !snapshot->menus.map)
				return false;
			const auto mark = ::RenderGraph::Frame::Revision::Mark();
			if (!hold.variables)
				hold.variables = mark.takenVariables;
			return mark.running && mark.adoptedVariables < hold.variables;
		}

		/** @brief A condition that must be met before a hold ends. */
		struct WaitRow
		{
			const char* name;
			std::uint32_t (*count)(const ScenePublication*);  // render thread, of the installed publication. 0 once met
			bool progress = true;                             // fewer than ever before is progress
			bool last = false;                                // asked only while every row above is met, so there is a publication
		};
		constexpr std::array<WaitRow, kWaitRows> kWaits{ {
			{ "the load's publication", [](const ScenePublication* a_publication) { return Fresh(a_publication) ? 0u : 1u; } },
			{ "waiting objects", [](const ScenePublication* a_publication) { return Fresh(a_publication) ? a_publication->TransientWaiting() : 0u; } },
			// Whether they change says nothing about how much is left.
			{ "claims changing", [](const ScenePublication*) { return ClaimsMoved() ? 1u : 0u; }, false },
			// Counts a family with nothing to draw yet too, since the engine attaches its objects once the hold ended.
			{ "draw families", [](const ScenePublication*) { return IndirectDraws::Get().DrawFamiliesNotReady(); } },
			{ "a family's programs or textures", [](const ScenePublication*) { return hold.lagThisFrame ? 1u : 0u; } },
			{ "a view not covered", [](const ScenePublication*) { return hold.heldThisFrame ? 1u : 0u; } },
			{ "the startup pipeline step", [](const ScenePublication*) { return DrawPipelines::Get().PrecompileKeysHoldingLoads() ? 1u : 0u; } },
			// Interior Sun's window casters cast no shadow until their pipelines are built.
			{ "window-clip casters", [](const ScenePublication*) { return IndirectDraws::Get().SunWindowCastersWaiting(); } },
			{ "geometries not in the scene yet", [](const ScenePublication* a_publication) { return MissingGeometries(*a_publication); }, true, true },
			{ "the map's frame revision", [](const ScenePublication*) { return MapRevisionPending() ? 1u : 0u; }, true, true },
		} };
		static_assert(kWaits.back().count != nullptr, "kWaits has kWaitRows rows");

		/** @brief The conditions that were unmet so far. */
		std::string WaitedText()
		{
			std::string text, reasons;
			for (std::size_t row = 0; row < kWaitRows; ++row)
				if (const auto& waited = hold.waited[row]; waited.frames)
					text += fmt::format("{}{} {} frames (at most {})", text.empty() ? "" : ", ", kWaits[row].name, waited.frames, waited.peak);
			for (std::size_t why = 0; why < kSetWaitReasons; ++why)
				if (hold.peakWaiting[why])
					reasons += fmt::format("{}{} {} in {} frames", reasons.empty() ? "" : ", ", kSetWaits[why].name, hold.peakWaiting[why], hold.waitedReasons[why]);
			if (!reasons.empty())
				text += fmt::format("; the objects by reason, at most: {}", reasons);
			return text.empty() ? "none" : text;
		}

		/** @brief Render thread. a_warn logs what still waits. */
		void Release(const Now& a_now, const char* a_why, bool a_warn)
		{
			const bool menu = a_now.menu;
			// The menu closes at the UI's next pass over its messages after the main thread posts the close.
			const bool closes = menu && MenuOpenInFrame();
			if (!MoveOn(a_now, closes ? HoldState::Releasing : HoldState::Idle))
				return;
			// The engine adds messages without a lock, so only its own thread posts one. A load that begins before the task runs moves the serial
			// and keeps its own menu open.
			if (closes)
				GameThread::Queue("Drawcall Limit Fix: the loading menu's close after a load", [serial = a_now.serial] {
					if (Current().serial != serial)
						return;
					if (auto* queue = RE::UIMessageQueue::GetSingleton())
						queue->AddMessage(RE::BSFixedString(RE::LoadingMenu::MENU_NAME), RE::UI_MESSAGE_TYPE::kHide, nullptr);
				});
			const double ms = MillisecondsSince(hold.begun.since);
			const char* mode = menu ? "the loading menu kept open" : hold.begun.reentry ? "a re-entry, the presents held" :
			                                                                              "the presents held (no loading menu)";
			// A load that begins first drops the kept end (OnLoadBegin).
			if (mistEndKept.load(std::memory_order_acquire) != MistEnd::None)
				GameThread::Queue("Drawcall Limit Fix: the Mist Menu's end after a load", [] { PostMistEnd(); });
			if (!hold.coverage.first.empty()) {
				std::string names;
				for (const auto& missing : hold.coverage.first)
					names += fmt::format("{}'{}' ({:08X})", names.empty() ? "" : "; ", missing.name, missing.formID);
				logger::info("[DCLF] load hold: {} of the world's {} geometries were not in the scene yet at the last comparison, the first: {}", hold.coverage.missing,
					hold.coverage.world, names);
			}
			if (!a_warn) {
				logger::info(
					"[DCLF] load hold: {} frames, {:.0f} ms ({}), {}; {} frames with a view DCLF could not draw yet "
					"({} occlusion maps, {} without shadow views, {} without reflection faces{}{}); waited for: {}; "
					"the world's {} geometries are in the scene",
					hold.frames, ms, mode, a_why, hold.held, hold.heldOcclusion, hold.heldShadow, hold.heldReflection, hold.begun.reentry ? ": " : "",
					hold.begun.reentry ? hold.begun.reentry : "", WaitedText(), hold.coverage.world);
				return;
			}
			const auto& view = Scene::FrameView::Get();
			const auto* publication = view.InstalledPublication();
			const auto claims = Scene::FrameView::Get().FrameClaims();
			logger::warn(
				"[DCLF] load hold: released after {} frames, {:.0f} ms ({}), {}. Still waiting: objects by reason: {}; "
				"draw families {}; startup pipeline keys {}; claims {}; the installed publication {} (built {}, committed at frame {}, the world's first frame {}); a view held this frame: "
				"{}; waited for: {}. What is not ready is not drawn until it is. Claims gate: {}",
				hold.frames, ms, mode, a_why, WaitingText(publication), IndirectDraws::Get().DrawFamiliesNotReady(), DrawPipelines::Get().PrecompileKeysHoldingLoads(),
				claims ? (hold.settled ? "installed, unchanged" : "installed, changing") : "not installed", publication ? publication->sequence : 0ull,
				publication && publication->built, publication ? publication->commitFrame : 0u, hold.firstFrame, hold.heldThisFrame ? "yes" : "no", WaitedText(),
				FrameDriver::Get().DescribeClaimsGate());
			// The textures a material wait is stuck on.
			logger::warn("[DCLF] load hold: texture requests not answered: {}", DCLF::GpuTextures::Get().DescribeWaiting(8));
		}

		/** @brief Render thread. a_waits is what the hold's progress is judged by, ~0u before the load's first publication. */
		bool Settled(std::uint32_t& a_waits)
		{
			const auto* publication = Scene::FrameView::Get().InstalledPublication();
			bool met = true;
			a_waits = 0;
			for (std::size_t row = 0; row < kWaitRows; ++row) {
				const auto& wait = kWaits[row];
				if (wait.last && !met)
					break;
				const std::uint32_t count = wait.count(publication);
				met = met && !count;
				a_waits += wait.progress ? count : 0u;
				auto& waited = hold.waited[row];
				waited.frames += count ? 1u : 0u;
				waited.peak = (std::max)(waited.peak, count);
			}
			if (Fresh(publication)) {
				for (std::size_t why = 0; why < kSetWaitReasons; ++why)
					if (kSetWaits[why].transient) {
						hold.peakWaiting[why] = (std::max)(hold.peakWaiting[why], publication->waiting[why]);
						hold.waitedReasons[why] += publication->waiting[why] ? 1u : 0u;
					}
			} else {
				a_waits = ~0u;
				// A newer publication is progress.
				if (const auto sequence = publication ? publication->sequence : 0u; sequence != std::exchange(hold.installed, sequence))
					hold.progress = std::chrono::steady_clock::now();
			}
			return met;
		}

		/** @brief Game thread. Holds the presents for a camera cut the set was not culled for. a_frame: the update's snapshot. */
		void StartReentry(const char* a_why, const Snapshot::FrameSnapshot* a_frame)
		{
			const auto now = Current().state;
			if ((now == HoldState::Idle || now == HoldState::Releasing) && !Scene::FrameView::Get().NotDrawingYet() && Scene::FrameView::LoadPhaseIn(a_frame) == Scene::LoadPhase::None) {
				NoteMenusBefore();
				StartHold({ .since = std::chrono::steady_clock::now(), .loadEpoch = a_frame ? a_frame->loadEpoch : Snapshot::LoadEpoch(), .firstSequence = SceneCapture::NextSequence(), .reentry = a_why },
					HoldState::Holding, false);
				logger::info("[DCLF] load hold: started (a re-entry: {}): the presents held, the last frame stays on screen", a_why);
			}
			NoteHeld(View::Shadow);
		}

		bool mapOpen = false;

		/**
		 * @brief The world map opening is a camera cut. The map's LOD under TES::lodLandRoot is attached only in its first frames, so presents
		 * are held until the map camera's set settles. Closing needs no hold, since the world stayed in the set (FrameGlobals::mapHidesWorld).
		 */
		void WatchMapStart()
		{
			auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			const bool now = ui && ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
			if (now && !mapOpen)
				StartReentry("the map menu opened (a camera cut: the map's LOD is not in the set culled with the world camera)", Snapshot::Building().get());
			mapOpen = now;
		}
	}

	bool Active() { return Current().state == HoldState::Holding; }

	std::string DescribeWaiting()
	{
		const auto* publication = Scene::FrameView::Get().InstalledPublication();
		if (!publication)
			return "no installed publication";
		const auto imports = DCLF::GpuTextures::Get().GetStats();
		const auto streaming = TextureStreaming::GetStats();
		return fmt::format(
			"publication {} (committed at scene frame {}, settled {}), objects waiting: {}; imports pending {}, answered {}; streamed textures {}, with a "
			"window {}, {} on screen coarser than asked for, windows built {}, load failures {}",
			publication->sequence, publication->commitFrame, publication->Settled(), WaitingText(publication), imports.requestsPending, imports.requestsAnswered,
			streaming.textures, streaming.withWindow, streaming.behind, streaming.windowsBuilt, streaming.loadFailures);
	}

	bool MenuHeld()
	{
		const auto now = Current();
		return now.menu && (now.state == HoldState::Holding || now.state == HoldState::Releasing);
	}

	bool PresentsHeld()
	{
		// Under a kept loading menu no world is drawn, so those frames may be shown.
		const auto now = Current();
		return now.state == HoldState::Holding && !now.menu;
	}

	void NoteHeld(View a_view)
	{
		if (Active())
			heldViews[static_cast<std::size_t>(a_view)].fetch_add(1, std::memory_order_relaxed);
	}

	void NoteLag()
	{
		if (Active())
			lagNoted.store(true, std::memory_order_relaxed);
	}

	void NoteUndrawable(View a_view, std::string_view a_why)
	{
		if (Active()) {
			NoteHeld(a_view);
			return;
		}
		// Nothing is drawn yet.
		auto& view = Scene::FrameView::Get();
		if (view.NotDrawingYet() || Scene::FrameView::LoadPhaseIn(Snapshot::Current().get()) != Scene::LoadPhase::None)
			return;
		::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Uncovered, ::RenderGraph::Frame::SegmentId::Count,
			fmt::format("DCLF: frame {}: {}", view.SceneStep(), a_why));
	}

	namespace
	{
		/** @brief Render thread, while holding. a_waits is ~0u when the frame did not count or the tables were not fresh. */
		void LogHoldStatus(bool a_compiling, std::uint32_t a_waits = ~0u)
		{
			const auto now = std::chrono::steady_clock::now();
			if (hold.lastStatus != std::chrono::steady_clock::time_point{} &&
				std::chrono::duration<double, std::milli>(now - hold.lastStatus).count() < kHoldStatusMs)
				return;
			const bool first = hold.lastStatus == std::chrono::steady_clock::time_point{};
			hold.lastStatus = now;
			if (first)
				return;
			logger::info(
				"[DCLF] load hold: still held after {:.0f} ms: {} game updates counted; frames skipped: scene repeated {}, no snapshot {}, render "
				"repeat {}, sub-step {}, other load epoch {} (hold's {}, last seen {}); waits {} (best {}), {:.0f} ms since progress{}; waited "
				"for: {}; the snapshot builder waits for {}",
				MillisecondsSince(hold.begun.since), hold.frames, hold.skippedScene, hold.skippedSnapshot, hold.skippedRepeat, hold.skippedSub,
				hold.skippedEpoch, hold.begun.loadEpoch, hold.lastEpochSeen, a_waits == ~0u ? std::string("none") : std::to_string(a_waits),
				hold.best == ~0u ? std::string("none") : std::to_string(hold.best), MillisecondsSince(hold.progress),
				a_compiling ? ", compiling" : "", WaitedText(), IndirectDraws::Get().DescribeBuilderWait());
		}
	}

	void OnFrameStart()
	{
		WatchMapStart();
		// The world's first frame under the kept menu.
		if (Current().state == HoldState::Closing) {
			CommitSharedPieces();
			Start start = newest;
			start.firstSequence = SceneCapture::NextSequence();
			StartHold(start, HoldState::Holding, true);
			logger::info("[DCLF] load hold: the world's first frame under the kept loading menu, {:.0f} ms after the load's end", MillisecondsSince(newest.since));
		}
		// A re-entry settles while a menu is open, so the tutorial box that opens over the map does not end the map's hold.
		if (const Now now = Current(); now.state == HoldState::Holding && !newest.reentry && CoversWaitingMenu(now))
			coversMenu.store(now.serial, std::memory_order_release);
	}

	namespace
	{
		/** @brief Render thread, frame end. Takes up the newest hold and what the frame's draws noted. */
		void TakeNotes(const Now& a_now)
		{
			if (a_now.state != HoldState::Idle && hold.begun.serial != a_now.serial) {
				hold = {};
				hold.begun = *started.Load();
				hold.progress = hold.updated = hold.begun.since;
			}
			const auto take = [](View a_view) { return heldViews[static_cast<std::size_t>(a_view)].exchange(0, std::memory_order_relaxed); };
			const std::uint32_t occlusion = take(View::Occlusion), shadow = take(View::Shadow), reflection = take(View::Reflection);
			hold.heldOcclusion += occlusion;
			hold.heldShadow += shadow;
			hold.heldReflection += reflection;
			hold.heldThisFrame = occlusion || shadow || reflection;
			hold.held += hold.heldThisFrame ? 1u : 0u;
			hold.lagThisFrame = lagNoted.exchange(false, std::memory_order_relaxed);
		}

		/** @brief Render thread. Notes finished builds as the hold's progress. True while shaders or pipelines are still building. */
		bool NoteBuilds(std::uint64_t a_familyRequested, std::uint64_t a_familyDone)
		{
			// A cold shader cache builds for many seconds while the waits stand still. A pipeline waits for its SPIR-V stages first, so finished
			// programs count too.
			const auto pipelines = DrawPipelines::Get().GetStats();
			const auto programs = ShaderPrograms::Get().GetStats();
			const std::uint64_t programsDone = std::uint64_t(programs.ready) + programs.failed + a_familyDone;
			// A startup key counts by the step's list, since a pipeline no object uses is let go without a ready count.
			const auto stages = ShaderPrograms::CountStages();
			const std::uint64_t builds =
				std::uint64_t(pipelines.main.ready) + pipelines.main.failed + pipelines.shadow.ready + pipelines.shadow.failed + pipelines.playBuildsFinished + stages.finished + programsDone;
			const auto startupKeys = DrawPipelines::Get().PrecompileKeysHoldingLoads();
			const bool compiling = pipelines.buildsInFlight > 0 || startupKeys > 0 || stages.requested > stages.finished ||
			                       std::uint64_t(programs.requested) + a_familyRequested > programsDone;
			if (builds != std::exchange(hold.builds, builds) || startupKeys < std::exchange(hold.startupKeys, startupKeys))
				hold.progress = std::chrono::steady_clock::now();
			// A load posts hundreds of base windows, and on a slow disk a material's count stands still for seconds while they build.
			if (const auto windows = TextureStreaming::BaseWindowsBuilt(); windows != std::exchange(hold.baseWindows, windows))
				hold.progress = std::chrono::steady_clock::now();
			return compiling;
		}

		/** @brief Render thread. Fewer waits than ever before are progress. */
		void NoteWaits(std::uint32_t a_waits)
		{
			if (a_waits < hold.best) {
				hold.best = a_waits;
				hold.progress = std::chrono::steady_clock::now();
			}
		}

		/**
		 * @brief Render thread, for a frame that does not count, usually because the game made no update since the last one. Without this a
		 * held screen would stay for as long as the main thread stands still.
		 *
		 * The kept loading menu is not released here: the stopped main thread would close it over an unfinished world once it runs again. A
		 * load without a menu reads from disk in its updates, so it gets the longer time.
		 */
		void CheckSkippedFrame(const Now& a_now)
		{
			const auto familyPrograms = Family::EngineDrawPrograms::ProgramCounts();
			const bool compiling = NoteBuilds(familyPrograms.requested, familyPrograms.done);
			const double stallMs = compiling || !hold.begun.reentry ? kBuildStallMs : kStallMs;
			if (!a_now.menu && MillisecondsSince(hold.updated) >= stallMs && MillisecondsSince(hold.progress) >= stallMs)
				Release(a_now, "the game stopped updating", true);
			else
				LogHoldStatus(compiling);
		}
	}

	void OnFrameEnd()
	{
		const Now now = Current();
		TakeNotes(now);
		if (now.state == HoldState::Releasing) {
			if (!MenuOpenInFrame())
				(void)MoveOn(now, HoldState::Idle);
			return;
		}
		if (now.state != HoldState::Holding) {
			if (now.state == HoldState::Closing && MillisecondsSince(hold.begun.since) >= kBuildStallMs && !std::exchange(hold.closingLogged, true))
				logger::warn("[DCLF] load hold: the loading menu's close is kept for {:.0f} ms and no world frame came", MillisecondsSince(hold.begun.since));
			return;
		}
		// A snapshot from before the load does not show its menu yet.
		if (now.menu && !MenuOpenInFrame() && Snapshot::Current() && Snapshot::Current()->loadEpoch == hold.begun.loadEpoch) {
			Release(now, "the loading menu closed by itself", true);
			return;
		}
		// The player cannot see the menu, and the hold may last for as long as shaders build.
		if (coversMenu.load(std::memory_order_acquire) == now.serial) {
			Release(now, "a menu under it waits for the player", true);
			return;
		}
		// The world is in the set, so nothing is left to wait for.
		if (hold.begun.reentry && Snapshot::Current()) {
			const bool map = Snapshot::Current()->menus.map;
			if (hold.mapSeen && !map) {
				Release(now, "the map closed", false);
				return;
			}
			hold.mapSeen |= map;
		}
		// A menu that freezes the world keeps one picture of it, which still misses what the hold waits for. So the next frame draws the
		// world again.
		if (::RenderGraph::Frame::Driver::Current().kind == ::RenderGraph::Frame::Kind::FrozenWorld)
			::RenderGraph::Engine::PostChain::MenuBackground().Request();
		// Only the first render of a game update's snapshot from the hold's load epoch counts, so the hold lasts the same number of updates
		// at any cadence.
		const std::uint32_t scene = Scene::FrameView::Get().SceneStep();
		const auto& snapshot = Snapshot::Current();
		const bool sceneSame = scene == 0 || scene == std::exchange(hold.lastScene, scene);
		// A menu that pauses the game stops the world, so what the hold waits for cannot arrive until it closes. The menu does not draw
		// through DCLF's set.
		if (sceneSame && scene != 0 && snapshot && snapshot->menus.paused && !now.menu) {
			Release(now, "the game paused under a menu", false);
			return;
		}
		if (sceneSame || !snapshot || Snapshot::Render().repeat || snapshot->sub != 0 || snapshot->loadEpoch != hold.begun.loadEpoch) {
			if (sceneSame)
				++hold.skippedScene;
			else if (!snapshot)
				++hold.skippedSnapshot;
			else if (Snapshot::Render().repeat)
				++hold.skippedRepeat;
			else if (snapshot->sub != 0)
				++hold.skippedSub;
			else {
				++hold.skippedEpoch;
				hold.lastEpochSeen = snapshot->loadEpoch;
			}
			CheckSkippedFrame(now);
			return;
		}
		if (!hold.firstFrame)
			hold.firstFrame = scene;
		hold.frames += snapshot->events.gameUpdates;
		// Nothing can arrive while a game update runs, so one as long as a stall is not a stall.
		if (MillisecondsSince(std::exchange(hold.updated, std::chrono::steady_clock::now())) >= kStallMs)
			hold.progress = hold.updated;
		std::uint32_t waits = 0;
		const auto familyPrograms = Family::EngineDrawPrograms::ProgramCounts();
		// Not every frame draws every family's objects, so a program still building counts by itself.
		hold.lagThisFrame |= familyPrograms.requested > familyPrograms.done;
		hold.settled = Settled(waits) ? hold.settled + 1 : 0;
		const bool compiling = NoteBuilds(familyPrograms.requested, familyPrograms.done);
		NoteWaits(waits);
		// Builds in flight and the load's first publication get longer before they count as a stall.
		const double stallMs = compiling || waits == ~0u ? kBuildStallMs : kStallMs;
		if (hold.settled >= kSettledFrames)
			Release(now, "settled", false);
		else if (MillisecondsSince(hold.progress) >= stallMs)
			Release(now, compiling ? "no build finished" : "no progress", true);
		else
			LogHoldStatus(compiling, waits);
	}

	namespace
	{
		/** @brief ServingThread::SetLoadingScreenActive(true) in the load coordinator (+0x11A). */
		struct LoadingScreenStart
		{
			static void thunk(bool a_active)
			{
				if (a_active) {
					OnLoadBegin();
					// Leaves the old scene now, so its memory is free for the area that loads. A load in one of the update's jobs keeps the
					// scene until its successor comes, since the ends run on the main thread only.
					if (::FrameAnchors::IsMainThread())
						FrameDriver::Get().LeaveWorld();
				}
				func(a_active);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool KeepsMistEnd(MistEnd a_end)
		{
			if (Current().state != HoldState::Closing)
				return false;
			mistEndKept.store(a_end, std::memory_order_release);
			logger::info("[DCLF] load hold: the Mist Menu's {} kept with the loading menu's close", a_end == MistEnd::FadeOut ? "fade-out" : "hide");
			return true;
		}

		/** @brief The coordinator's fade-out of the Mist Menu (+0x2E5). It hides itself once faded. */
		struct MistMenuFadeOut
		{
			static void thunk(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4)
			{
				if (!KeepsMistEnd(MistEnd::FadeOut))
					func(a1, a2, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The coordinator's hide of the Mist Menu (+0x3C0). */
		struct MistMenuHide
		{
			static void thunk(const RE::BSFixedString& a_menu, RE::UI_MESSAGE_TYPE a_type, bool a_arg)
			{
				mistHideArg = a_arg;
				if (!KeepsMistEnd(MistEnd::Hide))
					func(a_menu, a_type, a_arg);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void PostMistEnd()
		{
			switch (mistEndKept.exchange(MistEnd::None, std::memory_order_acq_rel)) {
			case MistEnd::FadeOut:
				MistMenuFadeOut::func(0, 0, 0, 0);
				break;
			case MistEnd::Hide:
				MistMenuHide::func(RE::BSFixedString(RE::MistMenu::MENU_NAME), RE::UI_MESSAGE_TYPE::kHide, mistHideArg);
				break;
			default:
				break;
			}
		}

		/**
		 * @brief Main thread, in the coordinator. The close at startup has no world behind it, so no world frame would ever end its hold, and
		 * the main menu may need the loading menu gone (a save with missing plugins first asks in a message box, which waits for that close).
		 */
		bool LoadedWorld()
		{
			auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
			if (!player || !player->GetParentCell())
				return false;
			if (player->Get3D2())
				return true;
			logger::info("[DCLF] load hold: none for this load, which ended without the player's 3D");
			return false;
		}

		/** @brief The coordinator's close of the loading menu (+0x211), kept for a hold. */
		struct LoadingMenuClose
		{
			static void thunk(RE::UIMessageQueue* a_queue, const RE::BSFixedString& a_menu, RE::UI_MESSAGE_TYPE a_type, RE::IUIMessageData* a_data)
			{
				if (a_type == RE::UI_MESSAGE_TYPE::kHide && a_menu.c_str() && std::string_view(a_menu.c_str()) == RE::LoadingMenu::MENU_NAME && LoadedWorld() && Begin())
					return;
				func(a_queue, a_menu, a_type, a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief UIMessageQueue's search for a queued message (SE 80060 / AE 82168). The HUD drops its messages while the loading menu is open,
		 * unless the menu's close is queued. The coordinator queues the HUD's refresh with the close, so a kept close still counts as queued.
		 */
		struct QueuedMessage
		{
			static bool thunk(RE::UIMessageQueue* a_queue, const RE::BSFixedString& a_menu, RE::UI_MESSAGE_TYPE a_type)
			{
				if (a_type == RE::UI_MESSAGE_TYPE::kHide && MenuKept() && a_menu.c_str() && std::string_view(a_menu.c_str()) == RE::LoadingMenu::MENU_NAME)
					return true;
				return func(a_queue, a_menu, a_type);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The message box's two tests for an open loading menu. The engine keeps a message box back while the loading menu is open, and asks for
		 * the box only once, right after the close it posts at a load's end. A box kept back under a kept close would never open, and the script that
		 * asked would wait for good. So a kept loading menu counts as closed here: the box opens above it, and the hold goes on below.
		 */
		template <int Site>
		struct MessageBoxLoadingTest
		{
			static bool thunk(RE::UI* a_ui, const RE::BSFixedString& a_menu) { return !MenuKept() && func(a_ui, a_menu); }
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief UI's test for an open menu that freezes the background (SE 79938 / AE 82075), for which Main::DrawFrame draws the world once.
		 * Open when the world first draws, it would freeze it before DCLF's objects are there and no later frame would end the hold.
		 */
		struct FreezeTest
		{
			static bool thunk(RE::UI* a_ui) { return func(a_ui) && !::Snapshot::WorldKeptLive(); }
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		::Snapshot::RegisterKeepWorldLive([] { return MenuKept(); });
		stl::detour_thunk<FreezeTest>(REL::RelocationID(79938, 82075));
		const auto coordinator = REL::RelocationID(13214, 13363).address();
		const auto start = coordinator + 0x11A, close = coordinator + 0x211, mistFade = coordinator + 0x2E5, mistHide = coordinator + 0x3C0;
		// Another plugin's hook at a site is called through, delayed to the hold's end where a hold keeps the call.
		namespace CodeCheck = ::RenderGraph::Engine::CodeCheck;
		CodeCheck::RequireChainedCall("load hold", "the loading screen's start", start, REL::RelocationID(34552, 35407).address());
		CodeCheck::RequireChainedCall("load hold", "the loading menu's close", close, REL::RelocationID(13530, 13631).address());
		CodeCheck::RequireChainedCall("load hold", "the Mist Menu's fade-out", mistFade, REL::RelocationID(51456, 52317).address());
		CodeCheck::RequireChainedCall("load hold", "the Mist Menu's hide", mistHide, REL::RelocationID(80077, 82180).address());
		const auto menuOpen = REL::RelocationID(79937, 82074).address();
		const auto boxQueued = REL::RelocationID(51422, 52271).address() + REL::Relocate(0x239, 0x2B6), boxShown = REL::RelocationID(51425, 52280).address() + 0x6F;
		CodeCheck::RequireChainedCall("load hold", "a queued message box's test for the loading menu", boxQueued, menuOpen);
		CodeCheck::RequireChainedCall("load hold", "an opening message box's test for the loading menu", boxShown, menuOpen);
		stl::write_thunk_call<LoadingScreenStart>(start);
		stl::write_thunk_call<LoadingMenuClose>(close);
		stl::write_thunk_call<MistMenuFadeOut>(mistFade);
		stl::write_thunk_call<MistMenuHide>(mistHide);
		stl::write_thunk_call<MessageBoxLoadingTest<0>>(boxQueued);
		stl::write_thunk_call<MessageBoxLoadingTest<1>>(boxShown);
		stl::detour_thunk<QueuedMessage>(REL::RelocationID(80060, 82168));
		logger::info("[DCLF] load hold installed: the loading menu stays up after each load until DCLF draws its objects");
	}
}
