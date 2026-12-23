// LoadHold: the hold after every load, until DCLF's claims settle.

#include "SceneRenderer/Render/LoadHold.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/SceneCoverage.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "RenderGraph/Async/Lanes.h"
#include "EnginePorts/CodeCheck.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Snapshot/Publication.h"
#include "Testing/Testing.h"
#include "TextureStreaming/Streamer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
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
			Idle,       // no hold
			Closing,  // menu close kept, last loading screen iterations still present
			Holding,  // world frames run off screen
			Releasing,  // close posted, menu open until the UI takes it
		};

		// The pass after the one that walked the load's cells joins the first frame's culls, so a publication whose pass took the frame
		// inputs two frames later has seen them, whether or not it committed anything. An ordering of frame inputs, not a wait: frame k's
		// inputs are posted after frame k - 1's culls.
		constexpr std::uint32_t kSettledFrames = 2;
		constexpr std::uint32_t kJoinFrames = 2;
		// No progress for this long ends the hold and logs what still waits. A hold has no time cap: a cold shader cache can build for
		// minutes after a feature change, and releasing the hold before the shadow epoch can record leaves the world without shadows.
		constexpr double kStallMs = 5000.0;
		// While builds are in flight, the time without a finished build that counts as a stall. A cold build can take seconds.
		constexpr double kBuildStallMs = 30000.0;

		std::atomic<HoldState> state{ HoldState::Idle };
		std::atomic<bool> withMenu{ false };
		// The loading model is the Mist Menu's, so its end is kept with the loading menu's close and held frames keep drawing it.
		enum class MistEnd : std::uint8_t
		{
			None,
			FadeOut,
			Hide,
		};
		std::atomic<MistEnd> mistEndKept{ MistEnd::None };
		bool mistHideArg = false;
		void PostMistEnd();

		// The test runner treats any state but Idle as a hold.
		void ReportHold(HoldState a_state)
		{
			Testing::Holds::Set("dclf:load-hold", a_state != HoldState::Idle);
			if (a_state == HoldState::Idle)
				Testing::Holds::Set("dclf:load-hold-world", false);
		}

		void StoreState(HoldState a_state)
		{
			state.store(a_state, std::memory_order_release);
			ReportHold(a_state);
		}

		HoldState ExchangeState(HoldState a_state)
		{
			const auto previous = state.exchange(a_state, std::memory_order_acq_rel);
			ReportHold(a_state);
			return previous;
		}
		// A re-entry that ended at a stall does not start again until a frame without its condition.
		bool reentryBlocked = false;
		bool reentryThisFrame = false;

		// The main thread writes these in Begin before publishing the state. The render thread reads them after.
		struct Hold
		{
			std::chrono::steady_clock::time_point start, progress;
			std::uint64_t firstSequence = 0;  // SceneCapture::NextSequence at the world's first frame: what attaches later is not waited for
			std::uint32_t firstFrame = 0, lastScene = 0, frames = 0, settled = 0;  // frames: game updates under the hold
			std::uint64_t loadEpoch = 0;  // the load epoch whose snapshots count
			std::uint32_t held = 0, heldOcclusion = 0, heldShadow = 0, heldReflection = 0;
			const char* reentry = nullptr;  // null for a load's hold
			std::uint32_t best = ~0u;  // fewer than this is progress
			// The pool reuses claim objects, so compare by object and publication frame.
			const void* claims = nullptr;
			std::uint32_t claimsFrame = 0;
			bool heldThisFrame = false, lagThisFrame = false;
			// Frames each condition was unmet, and the most objects that waited by reason.
			std::uint32_t waitedPublication = 0, waitedObjects = 0, waitedClaims = 0, waitedFamilies = 0, waitedLags = 0, waitedViews = 0, waitedMissing = 0, waitedPrecompile = 0, waitedWindowCasters = 0;
			// The geometries in the world that the adopted scene does not hold (SceneCoverage): the most, and the last comparison.
			std::uint32_t peakMissing = 0;
			SceneCoverage::Result coverage;
			std::array<std::uint32_t, kSetWaitReasons> peakWaiting{};
			std::uint64_t builds = 0;  // any finished build counts as progress
			std::uint64_t baseWindows = 0;  // so does any finished base window
			// Nearby actors the engine has not given 3D yet, at the hold's first world frame and at its release (~0u: not counted).
			std::uint32_t actorsWithout3DFirst = ~0u, actorsWithout3DLast = ~0u;
			// Frames that did not count, by the first reason, and the last status line's time (LogHoldStatus).
			std::uint32_t skippedScene = 0, skippedSnapshot = 0, skippedRepeat = 0, skippedSub = 0, skippedEpoch = 0;
			std::uint64_t lastEpochSeen = 0;
			std::chrono::steady_clock::time_point lastStatus{};
		};
		Hold hold;

		// Render thread. While a hold lasts, log what it waits on at most every kHoldStatusMs.
		constexpr double kHoldStatusMs = 10000.0;

		// Render thread. After a hold, log what still waits or is not in the scene yet at most every kAfterLogMs.
		constexpr double kAfterLogMs = 10000.0;
		// In the first such window the world is compared with the scene this often, on a background job.
		constexpr double kCoverageEveryMs = 100.0;
		constexpr std::size_t kCoverageSamples = 12;
		struct Coverage
		{
			std::mutex lock;
			std::uint32_t hold = 0;  // the holds released so far: an older one's job says nothing
			std::uint64_t released = 0;  // SceneCapture::NextSequence at the release
			std::uint32_t checks = 0, missingChecks = 0, peak = 0;
			std::uint32_t laterChecks = 0, laterPeak = 0;  // the same for what attached after the release
			double lastMs = 0.0;  // the last comparison with something missing, after the release
			std::vector<std::string> samples;
			ankerl::unordered_dense::set<const void*> seen;
			std::atomic<bool> running{ false };
		};
		// Never destroyed: a job may still use it while the process tears down.
		Coverage& AfterCoverage()
		{
			static auto* coverage = new Coverage();
			return *coverage;
		}
		struct After
		{
			std::chrono::steady_clock::time_point since{}, compared{};
			bool comparing = false;  // the first window after a hold
			std::uint32_t frames = 0, familyFrames = 0;
			std::array<std::uint32_t, kSetWaitReasons> peakWaiting{};
			bool logged = false;  // log the next window even when quiet, to say so
			// Actors without 3D at the release, until the frame the count first reaches 0 (logged once).
			std::uint32_t actorsWithout3D = 0, actorFrames = 0;
		};
		After after;

		/**
		 * @brief Main thread. The high-process actors that are enabled and have no 3D yet: the engine's queued loads of the actors
		 * near the player, which nothing draws until they finish. Logged only.
		 */
		std::uint32_t ActorsWithout3D()
		{
			auto* lists = CS_ENGINE_READ(Data, RecordTime, RE::ProcessLists::GetSingleton());
			if (!lists)
				return 0;
			std::uint32_t count = 0;
			for (const auto& handle : lists->highActorHandles) {
				const auto actor = handle.get();
				if (actor && !actor->IsDisabled() && !actor->IsDeleted() && !actor->Get3D())
					++count;
			}
			return count;
		}

		double MillisecondsSince(std::chrono::steady_clock::time_point a_start)
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_start).count();
		}

		/** @brief Render side: the loading menu as the frame sees it (native: the adopted snapshot's menus; guest: the live UI). */
		bool MenuOpenInFrame()
		{
			return Scene::FrameView::LoadingMenuIn(Snapshot::Current().get());
		}

		// ActorsWithout3D as the game side last counted it (OnFrameStart). Read by the render side.
		std::atomic<std::uint32_t> s_actorsWithout3D{ 0 };

		/** @brief Render side: the actors without 3D. The game half counted them, since the engine's jobs change its list beside the render. */
		std::uint32_t ActorsWithout3DInFrame()
		{
			return s_actorsWithout3D.load(std::memory_order_relaxed);
		}

		/**
		 * @brief Main thread. Brings the references placed in two rooms into the world. The cell's attach takes them out of their room and
		 * queues them for the portal graph's always-render list, and the engine commits that queue in an update the open loading menu
		 * stops. Committed now, they are built behind the menu with the rest. The commit takes the queue's own lock.
		 */
		void CommitSharedPieces()
		{
			using Commit = void (*)(RE::BSPortalGraph*);
			static REL::Relocation<Commit> commit{ REL::RelocationID(74417, 76141) };
			auto* sceneNode = CS_ENGINE_READ(ShaderManagerState, CapturePoint, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[0];
			if (auto* graph = sceneNode ? sceneNode->GetRuntimeData().portalGraph : nullptr)
				commit(graph);
		}

		/** @brief Main thread, under HoldLock (the render side reads and writes hold). Starts a hold. True when the menu's close is kept. */
		bool Begin()
		{
			const bool menu = Scene::FrameView::LoadingMenuOpen();
			if (!menu)
				CommitSharedPieces();
			hold = {};
			hold.start = hold.progress = std::chrono::steady_clock::now();
			hold.loadEpoch = Snapshot::LoadEpoch();
			hold.firstSequence = SceneCapture::NextSequence();
			SceneCoverage::Want(true);
			withMenu.store(menu, std::memory_order_relaxed);
			// Without a menu the main thread renders next, so hold the presents now.
			StoreState(menu ? HoldState::Closing : HoldState::Holding);
			logger::info("[DCLF] load hold: started ({})", menu ? "the loading menu kept open" : "no loading menu: the presents held, the last frame stays on screen");
			return menu;
		}

		/** @brief Main thread, under HoldLock. A load inside a hold ends it, since the new load posts its own close. */
		void OnLoadBegin()
		{
			// The new load shows the Mist Menu again, so drop the last one's kept end.
			mistEndKept.store(MistEnd::None, std::memory_order_relaxed);
			if (ExchangeState(HoldState::Idle) != HoldState::Idle)
				logger::info("[DCLF] load hold: a load began during the hold, which ends ({} frames, {:.0f} ms)", hold.frames, MillisecondsSince(hold.start));
		}

		std::string WaitingText(const ScenePublication* a_publication)
		{
			std::string text;
			if (a_publication)
				for (std::size_t why = 0; why < kSetWaitReasons; ++why)
					if (const auto count = a_publication->waiting[why])
						text += fmt::format("{}{} {}{}", text.empty() ? "" : ", ", kSetWaitReasonNames[why], count, (kSetTransientWaits >> why) & 1u ? "" : " (not waited for)");
			return text.empty() ? "none" : text;
		}

		std::string WaitedText()
		{
			std::string peaks;
			for (std::size_t why = 0; why < kSetWaitReasons; ++why)
				if (hold.peakWaiting[why])
					peaks += fmt::format("{}{} {}", peaks.empty() ? "" : ", ", kSetWaitReasonNames[why], hold.peakWaiting[why]);
			return fmt::format(
				"the load's publication {} frames, waiting objects {} frames (at most: {}), claims changing {} frames, draw families {} frames, a "
				"family's programs or textures {} frames, a view not covered {} frames, geometries not in the scene yet {} frames (at most {}), the startup pipeline step {} frames, window-clip casters {} frames",
				hold.waitedPublication, hold.waitedObjects, peaks.empty() ? "none" : peaks, hold.waitedClaims, hold.waitedFamilies, hold.waitedLags, hold.waitedViews,
				hold.waitedMissing, hold.peakMissing, hold.waitedPrecompile, hold.waitedWindowCasters);
		}

		/** @brief A geometry the scene does not hold, for the logs. Reads its name, which the tree's reference allows. */
		std::string MissingText(const SceneCoverage::Missing& a_missing)
		{
			const Snapshot::EngineReads::CaptureScope capture;
			const auto* geometry = static_cast<const RE::NiAVObject*>(a_missing.geometry);
			return fmt::format("'{}' ({:08X})", geometry->name.c_str() ? geometry->name.c_str() : "", a_missing.formID);
		}

		std::string Joined(const std::vector<std::string>& a_texts)
		{
			std::string text;
			for (const auto& one : a_texts)
				text += (text.empty() ? "" : "; ") + one;
			return text.empty() ? "none" : text;
		}

		/** @brief Render thread, at a release: the window after the hold begins. */
		void BeginAfter()
		{
			after = {};
			after.since = std::chrono::steady_clock::now();
			after.actorsWithout3D = hold.actorsWithout3DLast;
			after.comparing = after.logged = true;
			auto& coverage = AfterCoverage();
			const std::scoped_lock lock(coverage.lock);
			++coverage.hold;
			coverage.released = SceneCapture::NextSequence();
			coverage.checks = coverage.missingChecks = coverage.peak = coverage.laterChecks = coverage.laterPeak = 0;
			coverage.lastMs = 0.0;
			coverage.samples.clear();
			coverage.seen.clear();
		}

		/** @brief Render thread. Ends the hold. a_warn logs what still waits. */
		void Release(const char* a_why, bool a_warn)
		{
			const double ms = MillisecondsSince(hold.start);
			const bool menu = withMenu.load(std::memory_order_relaxed);
			const char* mode = menu ? "the loading menu kept open" : hold.reentry ? "a re-entry, the presents held" : "the presents held (no loading menu)";
			if (hold.reentry && a_warn)
				reentryBlocked = true;
			if (menu && MenuOpenInFrame()) {
				// The menu closes at the UI's next pass over its messages.
				StoreState(HoldState::Releasing);
				if (auto* queue = RE::UIMessageQueue::GetSingleton())
					queue->AddMessage(RE::BSFixedString(RE::LoadingMenu::MENU_NAME), RE::UI_MESSAGE_TYPE::kHide, nullptr);
				PostMistEnd();
			} else {
				StoreState(HoldState::Idle);
				PostMistEnd();
			}
			hold.actorsWithout3DLast = ActorsWithout3DInFrame();
			if (!hold.coverage.first.empty()) {
				std::vector<std::string> texts;
				for (const auto& missing : hold.coverage.first)
					texts.push_back(MissingText(missing));
				logger::info("[DCLF] load hold: {} of the world's {} geometries were not in the scene yet at the last comparison, the first: {}", hold.coverage.missing,
					hold.coverage.world, Joined(texts));
			}
			BeginAfter();
			if (!a_warn) {
				logger::info(
					"[DCLF] load hold: {} frames, {:.0f} ms ({}), {}; {} frames with a view DCLF could not draw yet "
					"({} occlusion maps, {} without shadow views, {} without reflection faces{}{}); waited for: {}; actors without 3D: {} at "
					"the first world frame, {} now; the world's {} geometries are in the scene",
					hold.frames, ms, mode, a_why, hold.held, hold.heldOcclusion, hold.heldShadow, hold.heldReflection, hold.reentry ? ": " : "",
					hold.reentry ? hold.reentry : "", WaitedText(), hold.actorsWithout3DFirst, hold.actorsWithout3DLast, hold.coverage.world);
				return;
			}
			const auto& view = Scene::FrameView::Get();
			const auto* publication = view.InstalledPublication();
			const auto claims = Scene::FrameView::Get().FrameClaims();
			logger::warn(
				"[DCLF] load hold: released after {} frames, {:.0f} ms ({}), {}. Still waiting: objects by reason: {}; "
				"draw families {}; claims {}; the installed publication {} (built {}, committed at frame {}, the world's first frame {}); a view held this frame: "
				"{}; waited for: {}; actors without 3D: {} at the first world frame, {} now. What is not ready is not drawn until it is. Claims gate: {}",
				hold.frames, ms, mode, a_why, WaitingText(publication), IndirectDraws::Get().DrawFamiliesWaiting(),
				claims ? (hold.settled ? "installed, unchanged" : "installed, changing") : "not installed", publication ? publication->sequence : 0ull,
				publication && publication->built, publication ? publication->commitFrame : 0u, hold.firstFrame, hold.heldThisFrame ? "yes" : "no", WaitedText(),
				hold.actorsWithout3DFirst, hold.actorsWithout3DLast, FrameDriver::Get().DescribeClaimsGate());
			// Names the textures a material wait is stuck on, and where each waits.
			logger::warn("[DCLF] load hold: texture requests not answered: {}", DCLF::GpuTextures::Get().DescribeWaiting(8));
		}

		/** @brief Render thread. Whether one world frame of a hold is settled. a_familyPrograms: a draw family's program is still building. */
		bool Settled(std::uint32_t& a_waits, bool a_familyPrograms)
		{
			const auto* publication = Scene::FrameView::Get().InstalledPublication();
			const bool fresh = publication && publication->built && publication->passFrame >= hold.firstFrame + kJoinFrames;
			const std::uint32_t transient = publication ? publication->TransientWaiting() : 0u;
			const bool objectsSettled = publication && publication->settled;
			const auto claims = Scene::FrameView::Get().FrameClaims();
			const bool stable = claims && claims.get() == hold.claims && claims->frame == hold.claimsFrame;
			hold.claims = claims.get();
			hold.claimsFrame = claims ? claims->frame : 0u;
			const std::uint32_t families = IndirectDraws::Get().DrawFamiliesWaiting();
			// Not every frame draws every family's objects (a frame draws two reflection faces), so a program still building counts by itself.
			const bool lag = hold.lagThisFrame || a_familyPrograms;
			// The startup pipeline step still building: the world shows once every object it lists can draw.
			const bool precompiling = DrawPipelines::Get().PrecompileHoldsLoads();
			// While Interior Sun clips the sun's casters at windows or has them drawn unculled, each caster casts no shadow until its pipelines are built.
			const std::uint32_t windowCasters = IndirectDraws::Get().SunWindowCastersWaiting();
			const bool others = fresh && objectsSettled && stable && !families && !lag && !hold.heldThisFrame && !precompiling && !windowCasters;
			// Last, since it walks the world: nobody draws what the scene does not hold.
			const bool compared = others && publication->tracked;
			if (compared)
				hold.coverage = SceneCoverage::Compare(*publication->tracked, hold.firstSequence, kCoverageSamples);
			const std::uint32_t missing = compared ? hold.coverage.missing : 0u;
			a_waits = transient + families + (lag ? 1u : 0u) + (hold.heldThisFrame ? 1u : 0u) + missing + (precompiling ? 1u : 0u) + windowCasters;
			hold.waitedPublication += fresh ? 0u : 1u;
			hold.waitedObjects += fresh && !objectsSettled ? 1u : 0u;
			hold.waitedClaims += stable ? 0u : 1u;
			hold.waitedFamilies += families ? 1u : 0u;
			hold.waitedLags += lag ? 1u : 0u;
			hold.waitedViews += hold.heldThisFrame ? 1u : 0u;
			hold.waitedMissing += missing ? 1u : 0u;
			hold.waitedPrecompile += precompiling ? 1u : 0u;
			hold.waitedWindowCasters += windowCasters ? 1u : 0u;
			hold.peakMissing = (std::max)(hold.peakMissing, missing);
			if (fresh)
				for (std::size_t why = 0; why < kSetWaitReasons; ++why)
					if ((kSetTransientWaits >> why) & 1u)
						hold.peakWaiting[why] = (std::max)(hold.peakWaiting[why], publication->waiting[why]);
			// The load's objects are not in the tables yet, so nothing counts as progress or stall.
			if (!fresh)
				a_waits = ~0u;
			return compared && !missing;
		}
	}

	namespace
	{
		/** @brief Render thread, in the window after a hold: posts a comparison of the world with the adopted scene, one at a time. */
		void CompareAfterHold(const ScenePublication* a_publication)
		{
			auto& coverage = AfterCoverage();
			if (!a_publication || !a_publication->tracked || MillisecondsSince(after.compared) < kCoverageEveryMs || coverage.running.exchange(true, std::memory_order_acq_rel))
				return;
			after.compared = std::chrono::steady_clock::now();
			// Only the tracked keys cross: the publication's last release belongs to the frame's path.
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Background, "DCLF scene coverage",
				[tracked = a_publication->tracked, since = after.since, hold = coverage.hold, released = coverage.released] {
					auto& coverage = AfterCoverage();
					const double ms = MillisecondsSince(since);
					const auto result = SceneCoverage::Compare(*tracked, released, kCoverageSamples);
					{
						const std::scoped_lock lock(coverage.lock);
						if (coverage.hold == hold) {
							++coverage.checks;
							coverage.peak = (std::max)(coverage.peak, result.missing);
							coverage.laterPeak = (std::max)(coverage.laterPeak, result.later);
							coverage.laterChecks += result.later ? 1u : 0u;
							if (result.missing) {
								++coverage.missingChecks;
								coverage.lastMs = ms;
							}
							for (const auto& missing : result.first)
								if (coverage.samples.size() < kCoverageSamples && coverage.seen.insert(missing.geometry).second)
									coverage.samples.push_back(MissingText(missing));
						}
					}
					coverage.running.store(false, std::memory_order_release);
				});
			if (!posted)
				coverage.running.store(false, std::memory_order_release);
		}

		/** @brief Render thread. Logs what waited to be drawn, and after a hold what was not in the scene yet, at most every kAfterLogMs. */
		void WatchAfterHold()
		{
			if (after.since == std::chrono::steady_clock::time_point{})
				after.since = std::chrono::steady_clock::now();
			++after.frames;
			after.familyFrames += IndirectDraws::Get().DrawFamiliesWaiting() ? 1u : 0u;
			const auto* publication = Scene::FrameView::Get().InstalledPublication();
			if (publication)
				for (std::size_t why = 0; why < kSetWaitReasons; ++why)
					after.peakWaiting[why] = (std::max)(after.peakWaiting[why], publication->waiting[why]);
			const double ms = MillisecondsSince(after.since);
			if (ms < kAfterLogMs) {
				if (after.comparing)
					CompareAfterHold(publication);
				return;
			}
			std::string peaks;
			for (std::size_t why = 0; why < kSetWaitReasons; ++why)
				if (after.peakWaiting[why])
					peaks += fmt::format("{}{} {}", peaks.empty() ? "" : ", ", kSetWaitReasonNames[why], after.peakWaiting[why]);
			const bool any = !peaks.empty() || after.familyFrames;
			if (any || after.logged)
				logger::info("[DCLF] not ready, not drawn: objects waiting, at most: {}; {} of {} frames with a draw family waiting; last {:.0f} ms",
					peaks.empty() ? "none" : peaks, after.familyFrames, after.frames, ms);
			if (after.comparing) {
				SceneCoverage::Want(false);
				auto& coverage = AfterCoverage();
				const std::scoped_lock lock(coverage.lock);
				if (coverage.missingChecks)
					logger::info("[DCLF] not in the scene yet after the load hold: at most {} of the geometries the world had at the release, in {} of {} comparisons, the last {:.0f} ms after it; the first: {}",
						coverage.peak, coverage.missingChecks, coverage.checks, coverage.lastMs, Joined(coverage.samples));
				else
					logger::info("[DCLF] after the load hold the scene held every geometry the world had at the release, in {} comparisons; of those attached since, at most {} were not in it yet, in {} of them",
						coverage.checks, coverage.laterPeak, coverage.laterChecks);
			}
			after = {};
			after.logged = any;
			after.since = std::chrono::steady_clock::now();
		}
	}

	namespace
	{
		bool mapOpen = false;

		bool mapWorld = false;  // the open map draws the world map (an exterior), not only the local map

		/**
		 * @brief The world map opening is a camera cut. The map's LOD under TES::lodLandRoot is attached only in its first
		 * frames, and DCLF's set does not hold it yet, so the frame is held as a re-entry until the map camera's set settles. Closing
		 * the world map is held the same way. In an interior the map shows only the local map, which draws through its own path and
		 * not through the world's set, so it starts no hold.
		 */
		void WatchMapStart()
		{
			auto* ui = CS_ENGINE_READ(UI, RecordTime, RE::UI::GetSingleton());
			const bool now = ui && ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
			if (now == mapOpen)
				return;
			mapOpen = now;
			if (!now) {
				// The world's objects are not in the set culled with the map camera.
				if (std::exchange(mapWorld, false))
					BeginReentry("the map menu closed (a camera cut back: the world is not in the set culled with the map camera)", Snapshot::Building().get());
				return;
			}
			const auto* tes = CS_ENGINE_READ(TES, RecordTime, RE::TES::GetSingleton());
			mapWorld = tes && !tes->interiorCell;
			if (mapWorld)
				BeginReentry("the map menu opened (a camera cut: the map's LOD is not in the set culled with the world camera)", Snapshot::Building().get());
		}
	}

	namespace
	{
		/**
		* @brief The hold's state is written by the game half (the frame start, the map's re-entry) and by the render side (held views,
		* the occlusion re-entry, the frame end), which run on two threads once native renders on its own thread. Held only for the
		* entry's own work.
		*/
		std::recursive_mutex& HoldLock()
		{
			static std::recursive_mutex lock;
			return lock;
		}
	}

	bool Active() { return state.load(std::memory_order_acquire) == HoldState::Holding; }

	std::string DescribeWaiting()
	{
		const auto* publication = Scene::FrameView::Get().InstalledPublication();
		if (!publication)
			return "no installed publication";
		const auto imports = DCLF::GpuTextures::Get().GetStats();
		const auto streaming = TextureStreaming::GetStats();
		return fmt::format(
			"publication {} (committed at scene frame {}, settled {}), objects waiting: {}; imports pending {}, answered {}; streamed textures {}, with a "
			"window {}, graph windows {}, load failures {}",
			publication->sequence, publication->commitFrame, publication->settled, WaitingText(publication), imports.requestsPending, imports.requestsAnswered,
			streaming.textures, streaming.withWindow, streaming.graphWindows, streaming.loadFailures);
	}

	bool MenuHeld()
	{
		const auto now = state.load(std::memory_order_acquire);
		return (now == HoldState::Holding || now == HoldState::Releasing) && withMenu.load(std::memory_order_relaxed);
	}

	bool PresentsHeld()
	{
		const auto now = state.load(std::memory_order_acquire);
		const bool menu = withMenu.load(std::memory_order_relaxed);
		// Guest's main thread draws the world under the kept loading menu, which does not cover it: those frames would show the world
		// half drawn. The last loading screen frame stays on screen until the menu closes. Native draws no
		// world while its snapshot's loading menu is open.
		if (menu && !::RenderGraph::Engine::Native::Active())
			return now == HoldState::Holding || now == HoldState::Releasing;
		return now == HoldState::Holding && !menu;
	}

	void NoteHeld(View a_view)
	{
		const std::lock_guard lock(HoldLock());
		if (!Active())
			return;
		++(a_view == View::Occlusion ? hold.heldOcclusion : a_view == View::Reflection ? hold.heldReflection :
																						 hold.heldShadow);
		if (!hold.heldThisFrame)
			++hold.held;
		hold.heldThisFrame = true;
	}

	void NoteLag()
	{
		const std::lock_guard lock(HoldLock());
		if (Active())
			hold.lagThisFrame = true;
	}

	void BeginReentry(const char* a_why, const Snapshot::FrameSnapshot* a_frame)
	{
		const std::lock_guard lock(HoldLock());
		reentryThisFrame = true;
		const auto now = state.load(std::memory_order_acquire);
		if ((now == HoldState::Idle || now == HoldState::Releasing) && !reentryBlocked && !Scene::FrameView::Get().NotDrawingYet() &&
			!Scene::FrameView::LoadShownIn(a_frame)) {
			hold = {};
			hold.start = hold.progress = std::chrono::steady_clock::now();
			hold.reentry = a_why;
			hold.firstSequence = SceneCapture::NextSequence();
			SceneCoverage::Want(true);
			hold.loadEpoch = a_frame ? a_frame->loadEpoch : Snapshot::LoadEpoch();
			withMenu.store(false, std::memory_order_relaxed);
			StoreState(HoldState::Holding);
			logger::info("[DCLF] load hold: started (a re-entry: {}): the presents held, the last frame stays on screen", a_why);
		}
		NoteHeld(View::Shadow);
	}

	void NoteUndrawable(View a_view, std::string_view a_why)
	{
		const std::lock_guard lock(HoldLock());
		if (Active()) {
			NoteHeld(a_view);
			return;
		}
		// Before the world draws, or under a loading screen, nothing is drawn yet.
		auto& view = Scene::FrameView::Get();
		if (view.NotDrawingYet() || Scene::FrameView::LoadShownIn(Snapshot::Current().get()))
			return;
		::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Uncovered, ::RenderGraph::Frame::SegmentId::Count,
			fmt::format("DCLF: frame {}: {}", view.SceneStep(), a_why));
	}

	namespace
	{
		/**
		 * @brief Render thread, while holding. Every kHoldStatusMs: the frames that counted and those skipped by reason, the last
		 * frame's waits against the best, and how long since progress. a_waits is ~0u when the frame did not count or the tables
		 * were not fresh.
		 */
		void LogHoldStatus(bool a_compiling, std::uint32_t a_waits)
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
				"repeat {}, sub-step {}, other load epoch {} (hold's {}, last seen {}); waits {} (best {}), {:.0f} ms since progress{}; unmet: "
				"publication {}, objects {}, claims {}, families {}, views {}, not in the scene {}, precompile {}, window-clip casters {}",
				MillisecondsSince(hold.start), hold.frames, hold.skippedScene, hold.skippedSnapshot, hold.skippedRepeat, hold.skippedSub,
				hold.skippedEpoch, hold.loadEpoch, hold.lastEpochSeen, a_waits == ~0u ? std::string("none") : std::to_string(a_waits),
				hold.best == ~0u ? std::string("none") : std::to_string(hold.best), MillisecondsSince(hold.progress),
				a_compiling ? ", compiling" : "", hold.waitedPublication, hold.waitedObjects, hold.waitedClaims, hold.waitedFamilies,
				hold.waitedViews, hold.waitedMissing, hold.waitedPrecompile, hold.waitedWindowCasters);
		}

		void LogHoldStatus(bool a_compiling) { LogHoldStatus(a_compiling, ~0u); }
	}

	void OnFrameStart()
	{
		const std::lock_guard lock(HoldLock());
		WatchMapStart();
		// The render side's measurement of the actors still loading, counted on the game side.
		s_actorsWithout3D.store(ActorsWithout3D(), std::memory_order_relaxed);
		const auto now = state.load(std::memory_order_acquire);
		if (now == HoldState::Idle || now == HoldState::Releasing)
			return;
		// The world's first frame under the kept menu. The load is done, so tables are built from here.
		if (now == HoldState::Closing) {
			CommitSharedPieces();
			hold.firstSequence = SceneCapture::NextSequence();
			StoreState(HoldState::Holding);
			Testing::Holds::Set("dclf:load-hold-world", true);
			logger::info("[DCLF] load hold: the world's first frame under the kept loading menu, {:.0f} ms after the load's end", MillisecondsSince(hold.start));
		}
	}

	void OnFrameEnd()
	{
		const std::lock_guard lock(HoldLock());
		const auto now = state.load(std::memory_order_acquire);
		if (now == HoldState::Releasing) {
			if (!MenuOpenInFrame())
				StoreState(HoldState::Idle);
			return;
		}
		const bool reentry = std::exchange(reentryThisFrame, false);
		if (!reentry)
			reentryBlocked = false;
		if (now != HoldState::Holding) {
			// Outside a load, what is not ready is not drawn.
			if (now == HoldState::Idle && !Scene::FrameView::LoadShownIn(Snapshot::Current().get())) {
				WatchAfterHold();
				if (after.actorsWithout3D) {
					++after.actorFrames;
					if (ActorsWithout3DInFrame() == 0) {
						logger::info("[DCLF] load hold: the last of the {} actors without 3D at the release got it {} frames later", after.actorsWithout3D,
							after.actorFrames);
						after.actorsWithout3D = 0;
					}
				}
			}
			return;
		}
		if (withMenu.load(std::memory_order_relaxed) && !MenuOpenInFrame()) {
			Release("the loading menu closed by itself", true);
			return;
		}
		// Only frames that drew the world count, and of those only the first render of a game update's snapshot from the hold's
		// load epoch: the hold counts snapshots, not render frames, so it lasts the same game updates at any cadence.
		const std::uint32_t scene = Scene::FrameView::Get().SceneStep();
		const auto& snapshot = Snapshot::Current();
		const bool sceneSame = scene == 0 || scene == std::exchange(hold.lastScene, scene);
		// A menu that pauses the game and draws no new scene step stops the world, so what the hold waits for cannot arrive until
		// the menu closes. The screen shows the menu, which does not draw through DCLF's set.
		if (sceneSame && scene != 0 && snapshot && snapshot->menus.paused && !withMenu.load(std::memory_order_relaxed)) {
			Release("the game paused under a menu", false);
			hold.heldThisFrame = hold.lagThisFrame = false;
			return;
		}
		if (sceneSame || !snapshot || Snapshot::Render().repeat || snapshot->sub != 0 || snapshot->loadEpoch != hold.loadEpoch) {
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
			LogHoldStatus(false);
			hold.heldThisFrame = hold.lagThisFrame = false;
			return;
		}
		if (!hold.firstFrame) {
			hold.firstFrame = scene;
			hold.actorsWithout3DFirst = ActorsWithout3DInFrame();
		}
		hold.frames += snapshot->events.gameUpdates;
		std::uint32_t waits = 0;
		const auto familyPrograms = Family::EngineDrawPrograms::ProgramCounts();
		hold.settled = Settled(waits, familyPrograms.requested > familyPrograms.done) ? hold.settled + 1 : 0;
		// A cold shader cache builds for many seconds while the counts stand still, so every finished build counts as progress.
		// A pipeline waits for its SPIR-V stages first, so a finished shader program counts too.
		const auto pipelines = DrawPipelines::Get().GetStats();
		const auto programs = ShaderPrograms::Get().GetStats();
		const std::uint64_t programsDone =
			std::uint64_t(programs.ready) + programs.failed + programs.shadowReady + programs.shadowFailed + familyPrograms.done;
		const std::uint64_t builds =
			std::uint64_t(pipelines.ready) + pipelines.failed + pipelines.shadowReady + pipelines.shadowFailed + programsDone;
		const bool compiling = pipelines.buildsInFlight > 0 || std::uint64_t(programs.requested) + programs.shadowRequested + familyPrograms.requested > programsDone;
		if (builds != std::exchange(hold.builds, builds))
			hold.progress = std::chrono::steady_clock::now();
		// A material waits for each of its textures' base windows, and a load posts hundreds of them, so a material's count stands
		// still while they build. A slow disk takes seconds, so every finished base window counts as progress too.
		if (const auto windows = TextureStreaming::BaseWindowsBuilt(); windows != std::exchange(hold.baseWindows, windows))
			hold.progress = std::chrono::steady_clock::now();
		if (waits == ~0u || waits < hold.best) {
			hold.best = waits == ~0u ? hold.best : waits;
			hold.progress = std::chrono::steady_clock::now();
		}
		// The shadow epoch cannot record without its pipelines, so builds in flight get longer before they count as a stall.
		// A build that never finishes still ends the hold.
		const double stallMs = compiling ? kBuildStallMs : kStallMs;
		if (hold.settled >= kSettledFrames)
			Release("settled", false);
		else if (MillisecondsSince(hold.progress) >= stallMs)
			Release(compiling ? "no build finished" : "no progress", true);
		else
			LogHoldStatus(compiling, waits);
		hold.heldThisFrame = hold.lagThisFrame = false;
	}

	namespace
	{
		/** @brief ServingThread::SetLoadingScreenActive(true) in the load coordinator (SE 13214 / AE 13363 +0x11A). */
		struct LoadingScreenStart
		{
			static void thunk(bool a_active)
			{
				if (a_active) {
					const std::lock_guard lock(HoldLock());
					OnLoadBegin();
				}
				func(a_active);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool KeepsMistEnd(MistEnd a_end)
		{
			if (state.load(std::memory_order_acquire) != HoldState::Closing || !withMenu.load(std::memory_order_relaxed))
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

		/** @brief The coordinator's hide of the Mist Menu (+0x3C0), its other way out of a load. */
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
		* @brief Main thread, in the coordinator. Whether the load put the player in a cell. The close at startup (to the main menu) has
		* no world behind it: no world frame would ever end its hold, and the main menu's next step can need the loading menu gone (a
		* save with missing plugins asks first in a message box, which waits for that close).
		*/
		bool LoadedWorld()
		{
			const auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			return player && player->GetParentCell();
		}

		/** @brief The coordinator's close of the loading menu (+0x211, AddMessage("Loading Menu", kHide)), kept for a hold. */
		struct LoadingMenuClose
		{
			static void thunk(RE::UIMessageQueue* a_queue, const RE::BSFixedString& a_menu, RE::UI_MESSAGE_TYPE a_type, RE::IUIMessageData* a_data)
			{
				if (a_type == RE::UI_MESSAGE_TYPE::kHide && a_menu.c_str() && std::string_view(a_menu.c_str()) == RE::LoadingMenu::MENU_NAME && LoadedWorld()) {
					const std::lock_guard lock(HoldLock());
					if (Begin())
						return;
				}
				func(a_queue, a_menu, a_type, a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief UIMessageQueue's search for a queued message of a menu and type (SE 80060 / AE 82168). The HUD drops its messages while the
		* loading menu is open, unless the menu's close is queued. The coordinator queues the HUD's refresh (its modes, the crosshair, the
		* activate prompt's key) with the close, so a close the hold keeps still counts as queued.
		*/
		struct QueuedMessage
		{
			static bool thunk(RE::UIMessageQueue* a_queue, const RE::BSFixedString& a_menu, RE::UI_MESSAGE_TYPE a_type)
			{
				if (a_type == RE::UI_MESSAGE_TYPE::kHide && state.load(std::memory_order_acquire) != HoldState::Idle && withMenu.load(std::memory_order_relaxed) &&
					a_menu.c_str() && std::string_view(a_menu.c_str()) == RE::LoadingMenu::MENU_NAME)
					return true;
				return func(a_queue, a_menu, a_type);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		const auto coordinator = REL::RelocationID(13214, 13363).address();
		const auto start = coordinator + 0x11A, close = coordinator + 0x211, mistFade = coordinator + 0x2E5, mistHide = coordinator + 0x3C0;
		// Each thunk calls on, the close and the Mist Menu's ends later while a hold keeps them, so another plugin's hook there is called
		// through, delayed to the hold's end.
		namespace CodeCheck = ::RenderGraph::Engine::CodeCheck;
		CodeCheck::RequireChainedCall("load hold", "the loading screen's start", start, REL::RelocationID(34552, 35407).address());
		CodeCheck::RequireChainedCall("load hold", "the loading menu's close", close, REL::RelocationID(13530, 13631).address());
		CodeCheck::RequireChainedCall("load hold", "the Mist Menu's fade-out", mistFade, REL::RelocationID(51456, 52317).address());
		CodeCheck::RequireChainedCall("load hold", "the Mist Menu's hide", mistHide, REL::RelocationID(80077, 82180).address());
		stl::write_thunk_call<LoadingScreenStart>(start);
		stl::write_thunk_call<LoadingMenuClose>(close);
		stl::write_thunk_call<MistMenuFadeOut>(mistFade);
		stl::write_thunk_call<MistMenuHide>(mistHide);
		stl::detour_thunk<QueuedMessage>(REL::RelocationID(80060, 82168));
		logger::info("[DCLF] load hold installed: the loading menu stays up after each load until DCLF draws its objects");
	}
}
