// Native's routed game updates and their render half, in the order of Main::DrawFrame (AE 36555, SE 35556).

#include "RenderGraph/Native/RenderThread.h"

#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/EndWaitMover.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/FrameLimiter.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/ParkGate.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/Native/PresentTrace.h"
#include "RenderGraph/Native/Presentation.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/AtomicStats.h"
#include "Utils/Clocks.h"
#include "Utils/CodeAddress.h"
#include "Utils/Switches.h"

#include "Globals.h"
#include "Utils/FrameTiming.h"
#include "Utils/UProfWindow.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace RenderGraph::Engine::Native::RenderThread
{
	namespace
	{
		using Access::Global;

		/** @brief Null when the snapshot carries no routed frame. */
		const FramePayload* PayloadOf(const Snapshot::FrameSnapshot& a_snapshot)
		{
			return static_cast<const FramePayload*>(a_snapshot.nativeFrame.get());
		}

		thread_local bool t_routedRender = false;
		thread_local bool t_renderThread = false;
		thread_local bool t_interfaceRedirect = false;
		thread_local bool t_preDisplay = false;

		/** @brief The target of Main::DrawFrame's DrawInterface call (SE +0x3AB, AE +0x371) when another plugin redirected it (PGLite draws
		*  its menu there), else null. */
		using DrawInterfaceCall = void (*)(RE::UI*);
		DrawInterfaceCall InterfaceRedirect()
		{
			static const auto site = REL::RelocationID(35556, 36555).address() + REL::Relocate(0x3AB, 0x371);
			static const auto drawInterface = REL::RelocationID(79947, 82084).address();
			const auto target = Util::VersionedRelocation::GetCallTarget(site);
			return target && target != drawInterface ? reinterpret_cast<DrawInterfaceCall>(target) : nullptr;
		}

		/** @brief For the threads in ServeForeignPresent. */
		struct Presents
		{
			std::mutex mutex;
			std::condition_variable changed;
			std::uint64_t count = 0;
		};
		Presents& g_presents = *new Presents;  // never destroyed: the render thread runs until the process ends

		ParkGate& Gate()
		{
			static auto* gate = new ParkGate;  // never destroyed, as above
			return *gate;
		}

		void Loop()
		{
			t_renderThread = true;
			::SetThreadDescription(::GetCurrentThread(), L"CS native render thread");
			// It is the frame's critical path and outranks the preparation workers.
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
			const Frame::Driver::GameSnapshotRenderScope scope;
			auto& gate = Gate();
			for (;;) {
				gate.StandIfAsked([&] {
					// Another thread drives the host while this one is parked: no late recording may still run.
					RenderGraphRuntime::Get().JoinLateRecording();
				});
				RenderHalf();
			}
		}

		/**
		 * @brief Other plugins' hooks on Renderer::End's first call (+0x9), the frame timer's start (SE 101780, AE 109135). Plugins use it as a
		 * call once a frame: for ImGui menus (dMenu, wheeler, PrismaUI) and for game work (BobbingFramework). They expect the game thread at the
		 * end of Main::DrawFrame, but a routed render's End runs on the render thread, where game work would race the next update.
		 *
		 * So the render owner takes the site before each routed End (Adopt) and keeps what it held as a hook target. On the render thread
		 * EndCall starts the timer only, and the game thread runs the hooks at the routed update's end (RunAtUpdateEnd). An End on any other
		 * thread runs them in place. A later hook on the site is taken at the next Adopt: it leads on to EndCall, which goes on to the
		 * target before it.
		 */
		namespace EndTimerHooks
		{
			using Call = void (*)(std::int32_t);
			constexpr std::size_t kMaxHooks = 16;
			constexpr std::ptrdiff_t kNoRun = PTRDIFF_MIN;

			// Oldest first. The first leads down to the timer's start, each later one to EndCall.
			std::array<std::atomic<Call>, kMaxHooks> g_hooks{};
			std::atomic<std::size_t> g_count{ 0 };
			// CS's own target at the site, a trampoline into EndCall.
			std::uintptr_t g_ownTarget = 0;
			// The index of the target EndCall goes on to, -1 for the timer's start, kNoRun outside a run of the hooks.
			thread_local std::ptrdiff_t t_next = kNoRun;
			// In RunAtUpdateEnd the timer's start does nothing: the render thread starts it for the frame.
			thread_local bool t_atUpdateEnd = false;

			std::uintptr_t Site() { return REL::RelocationID(75461, 77246).address() + 0x9; }

			/** @brief Looks past an SKSE trampoline into the hook. */
			std::string Owner(std::uintptr_t a_target)
			{
				return Util::CodeAddress::Describe(Util::CodeAddress::PastStubs(reinterpret_cast<const void*>(a_target)));
			}

			struct TimerStart
			{
				static void thunk(std::int32_t a_timer)
				{
					if (!t_atUpdateEnd)
						func(a_timer);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Runs the newest of a_count targets, which leads down through the older ones to the timer's start. */
			void RunFrom(std::size_t a_count, std::int32_t a_timer)
			{
				const auto saved = std::exchange(t_next, static_cast<std::ptrdiff_t>(a_count) - 2);
				g_hooks[a_count - 1].load(std::memory_order_acquire)(a_timer);
				t_next = saved;
			}

			/** @brief CS's call at the site. */
			void EndCall(std::int32_t a_timer)
			{
				if (t_next != kNoRun) {
					// A hook led on to CS's call: the target before it, or the timer below the oldest.
					if (t_next < 0)
						return TimerStart::thunk(a_timer);
					const auto index = static_cast<std::size_t>(t_next--);
					return g_hooks[index].load(std::memory_order_acquire)(a_timer);
				}
				const auto count = g_count.load(std::memory_order_acquire);
				if (t_renderThread || !count)
					return TimerStart::thunk(a_timer);
				RunFrom(count, a_timer);
			}

			/** @brief Render owner, before End: puts CS's call at the site and keeps what held it as a hook target. */
			void Adopt()
			{
				if (!TimerStart::func.address())
					return;
				const auto site = Site();
				const auto target = Util::VersionedRelocation::GetCallTarget(site);
				if (!target || target == g_ownTarget)
					return;
				static const auto timer = REL::RelocationID(101780, 109135).address();
				if (target != timer) {
					const auto count = g_count.load(std::memory_order_relaxed);
					if (count == kMaxHooks) {
						static std::once_flag s_full;
						std::call_once(s_full, [&] {
							logger::warn("[ORG native] Renderer::End's timer call: more than {} hooks; {} runs on the render thread", kMaxHooks,
								Owner(target));
						});
						return;
					}
					g_hooks[count].store(reinterpret_cast<Call>(target), std::memory_order_relaxed);
					g_count.store(count + 1, std::memory_order_release);
					logger::info(
						"[ORG native] Renderer::End's timer call is hooked by {}; the hook runs on the game thread at each routed update's "
						"end, where Main::DrawFrame calls End, and not on the render thread",
						Owner(target));
				}
				if (!g_ownTarget) {
					SKSE::GetTrampoline().write_call<5>(site, &EndCall);
					g_ownTarget = Util::VersionedRelocation::GetCallTarget(site);
				} else {
					const auto displacement = static_cast<std::int32_t>(static_cast<std::intptr_t>(g_ownTarget) - static_cast<std::intptr_t>(site + 5));
					REL::safe_write(site + 1, &displacement, sizeof(displacement));
				}
			}

			/** @brief Game thread, at a routed update's end. */
			void RunAtUpdateEnd()
			{
				const auto count = g_count.load(std::memory_order_acquire);
				if (!count)
					return;
				ZoneScopedN("CS.Native.EndTimerHooks");
				static std::once_flag s_first;
				std::call_once(s_first, [&] {
					logger::info("[ORG native] Renderer::End's timer call: {} hook target(s) run on the game thread ({}) at the routed update's end",
						count, ::GetCurrentThreadId());
				});
				t_atUpdateEnd = true;
				RunFrom(count, 1);
				t_atUpdateEnd = false;
			}

			void Install()
			{
				stl::detour_thunk<TimerStart>(REL::RelocationID(101780, 109135));
				if (!TimerStart::func.address())
					logger::warn(
						"[ORG native] the frame timer's start could not be detoured; other plugins' hooks on Renderer::End's timer call run on "
						"the render thread");
			}
		}

		/**
		 * @brief Other plugins' hooks on Main::DrawFrame's call of Renderer::End (SE 35556 +0x596, AE 36555 +0x601). Hitch Hunter counts frames
		 * there, and until its count moves on it puts each 3D rebuild task back in the engine's queue. Each waiting task holds a reference to its
		 * actor, whose count has 10 bits: at 1024 it wraps to 0 and the actor is destroyed while in use. A routed update runs no DrawFrame, so
		 * the game thread runs the hook at the update's end. The Renderer::End it goes on to returns at once there.
		 */
		namespace EndCallHook
		{
			thread_local bool t_running = false;

			struct EngineEnd
			{
				static void thunk(RE::BSGraphics::Renderer* a_renderer)
				{
					if (!t_running)
						func(a_renderer);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			void Run()
			{
				static const auto site = REL::RelocationID(35556, 36555).address() + REL::Relocate(0x596, 0x601);
				static const auto end = REL::RelocationID(75461, 77246).address();
				const auto target = Util::VersionedRelocation::GetCallTarget(site);
				if (!target || target == end)
					return;
				ZoneScopedN("CS.Native.EndCallHook");
				static std::once_flag s_first;
				std::call_once(s_first, [&] {
					logger::info(
						"[ORG native] Main::DrawFrame's call of Renderer::End is hooked by {}; the hook runs on the game thread at each routed "
						"update's end",
						EndTimerHooks::Owner(target));
				});
				t_running = true;
				reinterpret_cast<decltype(&EngineEnd::thunk)>(target)(RE::BSGraphics::Renderer::GetSingleton());  // engine-read: the hooked call's own argument, on the game thread
				t_running = false;
			}

			void Install()
			{
				stl::detour_thunk<EngineEnd>(REL::RelocationID(75461, 77246));
				if (!EngineEnd::func.address())
					RenderGraph::Fatal("native render thread", "Renderer::End could not be hooked, so other plugins' hooks on its call would present");
			}
		}

		/** @brief The render thread's frame-rate waits inside End, moved to before its next frame (EndWaitMover). Render thread. */
		namespace EndWait
		{
			using Clock = std::chrono::steady_clock;
			EndWaitMover g_mover;
			Clock::time_point g_entered{};  // End's entry, until the Present hook is reached

			bool On()
			{
				static const bool s_on = !Switches::Off("CS_NATIVE_MOVE_END_WAIT");
				return s_on && !FrameLimiter::TookOver();
			}

			void Sleep()
			{
				const double sleepMs = On() ? g_mover.SleepMs() : 0.0;
				TracyPlot("CS.Native.MovedEndWaitMs", sleepMs);
				if (sleepMs <= 0.0)
					return;
				ZoneScopedN("CS.Native.MovedEndWait");
				const auto until = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(sleepMs));
				// Queued driver frees run first; the sleep is shorter by what they took.
				if (FreeSlice::On()) {
					FreeSlice::Begin(FreeSlice::Window::Limiter, sleepMs);
					FreeSlice::Run();
					FreeSlice::End();
				}
				Util::SleepUntil(until);
				FrameTiming::AddWaitMs(sleepMs);
				PresentTrace::Current().movedSleepMs = static_cast<float>(sleepMs);
			}

			void Entered()
			{
				if (t_renderThread)
					g_entered = Clock::now();
			}
		}

		std::atomic<bool> g_deactivated{ false };

		/** @brief Main::SetActive (SE 35598, AE 36606), on the window's thread. */
		struct SetActive
		{
			static void thunk(RE::Main* a_main, bool a_active)
			{
				func(a_main, a_active);
				g_deactivated.store(!a_main->GetRuntimeData().gameActive, std::memory_order_release);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::DrawFrame (SE 35556, AE 36555) renders on the game thread, so it parks the render thread first. */
		struct DrawFrame
		{
			static void thunk(RE::Main* a_main)
			{
				Park();
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The window calls of the engine's window apply (SE 75454, AE 77239), which Renderer::Begin makes in full screen. From the render
		 * thread they would wait for the game thread's window while the game thread may wait for Renderer::Lock: a deadlock. There they are
		 * posted instead.
		 */
		struct WindowShow
		{
			static BOOL thunk(HWND a_window, int a_command)
			{
				return t_renderThread ? ::ShowWindowAsync(a_window, a_command) : func(a_window, a_command);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct WindowPosition
		{
			static BOOL thunk(HWND a_window, HWND a_after, int a_x, int a_y, int a_width, int a_height, UINT a_flags)
			{
				return func(a_window, a_after, a_x, a_y, a_width, a_height, t_renderThread ? (a_flags | SWP_ASYNCWINDOWPOS) : a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Counts since the last stats line. */
		struct Stats
		{
			std::atomic<std::uint64_t> routed{ 0 }, unrouted{ 0 }, renders{ 0 }, repeats{ 0 };
			std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Wait::Count)> waitMaxUs{};
		} g_stats;

		/** @brief The thread's scrap heap, marked before the world and released after it. */
		struct ScrapHeapScope
		{
			ScrapHeapScope()
			{
				heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
				using Mark = void (*)(RE::ScrapHeap*);
				static REL::Relocation<Mark> mark{ REL::RelocationID(66889, 68150) };
				mark(heap);
			}
			~ScrapHeapScope()
			{
				using Release = void (*)(RE::ScrapHeap*);
				static REL::Relocation<Release> release{ REL::RelocationID(66890, 68151) };
				release(heap);
			}
			ScrapHeapScope(const ScrapHeapScope&) = delete;
			ScrapHeapScope& operator=(const ScrapHeapScope&) = delete;
			RE::ScrapHeap* heap = nullptr;
		};

		/**
		* @brief Renderer::Begin's body (SE 75460, AE 77245) as a routed render needs it, without Renderer::Lock. Other threads take that lock
		* for work on the engine's context, targets and device, which a routed render does not touch. One that runs engine code (volumetric
		* lighting, the interface drawn inline) takes the lock and the engine's own body.
		*/
		namespace Bodies
		{
			bool& InFrame() { return Global<bool>(REL::RelocationID(525009, 411490)); }

			/**
			* @brief Left out: the context's ClearState and its constant buffer 12, as nothing is drawn through the engine's context, and the window
			* and screen size, which NoteWindowResize sets.
			*/
			void Begin()
			{
				InFrame() = true;
				// CS's Main_UpdateJitter hooks sit on this call: Upscaling's or HDR's frame start, CS's jitter and the frame camera.
				static const auto jitterSite = Util::VersionedRelocation::RendererBeginJitterCall();
				static const auto jitter = reinterpret_cast<void (*)(RE::BSGraphics::State*)>(Util::VersionedRelocation::GetCallTarget(jitterSite));
				if (!jitter)
					RenderGraph::Fatal("native render thread", "Renderer::Begin's jitter call is not a call; another plugin may have patched it");
				jitter(RE::BSGraphics::State::GetSingleton());
				using ResetShadowState = void (*)(RE::BSGraphics::RendererShadowState*);
				static REL::Relocation<ResetShadowState> resetShadowState{ REL::RelocationID(75622, 77437) };
				resetShadowState(RE::BSGraphics::RendererShadowState::GetSingleton());
			}
		}
	}

	bool InInterfaceRedirect()
	{
		return t_interfaceRedirect;
	}

	bool InPreDisplay()
	{
		return t_preDisplay;
	}

	bool Routes(const Snapshot::FrameSnapshot& a_snapshot)
	{
		if (!Scene::Owns())
			return false;
		const bool routed = a_snapshot.kind == Snapshot::FrameKind::World;
		(routed ? g_stats.routed : g_stats.unrouted).fetch_add(1, std::memory_order_relaxed);
		return routed;
	}

	std::shared_ptr<const FramePayload> GameFrame(RE::Main* a_main, const Snapshot::FrameSnapshot& a_snapshot)
	{
		ZoneScopedN("CS.Native.GameFrame");
		auto payload = std::make_shared<FramePayload>();
		auto* ui = RE::UI::GetSingleton();
		// The menus' UI game logic.
		using PreDisplay = void (*)(RE::UI*);
		static REL::Relocation<PreDisplay> preDisplay{ REL::RelocationID(79948, 82085) };
		t_preDisplay = true;
		preDisplay(ui);
		t_preDisplay = false;
		// The engine's 512 slots for blended groups are used again from the first, as in DrawFrame. A plugin that culls a scene in PreDisplay
		// takes slots, and the engine never checks the limit.
		using ReuseGroupSlots = void (*)();
		static REL::Relocation<ReuseGroupSlots> reuseGroupSlots{ REL::RelocationID(100856, 107646) };
		reuseGroupSlots();
		Global<bool>(REL::RelocationID(516934, 403436)) = false;  // gIsInMenuMode2
		{
			const ScrapHeapScope scrap;
			// WorldPtToScreenPt3's camera.
			using SetScreenCamera = void (*)(RE::NiCamera*);
			static REL::Relocation<SetScreenCamera> setScreenCamera{ REL::RelocationID(50744, 51639) };
			setScreenCamera(RE::Main::WorldRootCamera());
			payload->prepared = Scene::PrepareRouted(a_main, a_snapshot);
		}
		// The console's TVL flags. The render half draws it.
		if (Global<const bool>(REL::RelocationID(528190, 415135)) && Global<const bool>(REL::RelocationID(528189, 415134))) {
			payload->volumetricLighting = true;
			payload->volumetricTarget = Global<const std::int32_t>(REL::RelocationID(513720, 391674)) == 0 ? 0x4D : 0x4F;
		}
		// The UI jobs' wait. servingStateIs compares its whole argument with the serving thread's state (1: the frame jobs run).
		using ServingStateIs = bool (*)(std::uint32_t);
		static REL::Relocation<ServingStateIs> servingStateIs{ REL::RelocationID(34551, 35406) };
		using WaitForJobTask = void (*)(std::uint32_t, std::uint32_t);
		static REL::Relocation<WaitForJobTask> waitForJobTask{ REL::RelocationID(68167, 69516) };
		if (servingStateIs(1)) {
			ZoneScopedN("CS.Native.GameFrame.JobWait");
			const auto start = std::chrono::steady_clock::now();
			waitForJobTask(0, 2);
			CountWait(Wait::FrameJobs, std::chrono::steady_clock::now() - start);
		}
		// A menu that pauses, the map, a book and a menu with a 3D scene draw their scenes, copies and effects between the displays, so the
		// render half calls DrawInterface itself.
		if (Scaleform::RecordsUiOnly(a_snapshot)) {
			Scaleform::ProduceUi(ui);
			// No DrawFrame runs, so another plugin's redirect of its interface call is called here. Its own call of DrawInterface returns at once.
			if (const auto redirect = InterfaceRedirect()) {
				t_interfaceRedirect = true;
				redirect(ui);
				t_interfaceRedirect = false;
			}
		} else {
			payload->interfaceInline = true;
		}
		// The save screenshot request, with the player's 3D. The frozen frame's requests (36858, 36857) don't apply to a world frame.
		if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->GetParentCell() && player->Get3D2()) {
			using Request = void (*)();
			static REL::Relocation<Request> request{ REL::RelocationID(35888, 36859) };
			request();
		}
		using SceneGraphUpkeep = void (*)(RE::NiNode*);
		static REL::Relocation<SceneGraphUpkeep> sceneGraphUpkeep{ REL::RelocationID(74986, 76748) };
		sceneGraphUpkeep(RE::Main::WorldRootNode());
		using ReturnPasses = void (*)();
		static REL::Relocation<ReturnPasses> returnPasses{ REL::RelocationID(100722, 107502) };
		returnPasses();
		return payload;
	}

	void RenderHalf()
	{
		ZoneScopedN("CS.Native.RenderHalf");
		const UProfWindow::Scope uprofWindow("CS.Native.RenderHalf");
		const bool outer = std::exchange(t_routedRender, true);
		PluginPresents::BeginRender();
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		using Lock = void (*)(RE::BSGraphics::Renderer*);
		static REL::Relocation<Lock> engineLock{ REL::RelocationID(75458, 77243) };
		static REL::Relocation<Lock> unlock{ REL::RelocationID(75459, 77244) };
		const auto lock = [&](RE::BSGraphics::Renderer* a_renderer) {
			ZoneScopedN("CS.Native.RenderLock");
			const auto asked = std::chrono::steady_clock::now();
			engineLock(a_renderer);
			CountWait(Wait::RenderLock, std::chrono::steady_clock::now() - asked);
		};
		// Waits for the GPU before the adoption, so the render takes the newest snapshot once there is room for it, and before any lock, so
		// game-thread code that takes the lock does not wait too.
		{
			const auto paceStart = std::chrono::steady_clock::now();
			// A frame's first call comes before its thread takes rendering over.
			if (FrameAnchors::IsRenderOwner()) {
				Presentation::Get().Pace(FreeSlice::On());
				RenderGraphRuntime::Get().WaitFrameSlot(FrameClock::BeginFrame() + 1);
			}
			const double waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - paceStart).count();
			FrameTiming::AddWaitMs(waitedMs);
			PresentTrace::Current().gpuWaitMs = static_cast<float>(waitedMs);
		}
		// The frame-rate limit's wait comes before the adoption too, and only one limiter waits: Reflex while it sleeps, else CS's. Waits that
		// other plugins keep inside End, moved here, come first: Reflex marks the frame's start after its sleep.
		if (t_renderThread) {
			EndWait::Sleep();
			// Read once: the game thread can turn Reflex on or off meanwhile, and then both would wait, or neither.
			const bool reflex = FrameLimiter::ReflexPaces();
			FrameLimiter::Pace(reflex);
			// Reflex's wake time is absolute, so queued driver frees run first, in a budget under the sleeps it predicts.
			const bool slice = FreeSlice::On() && reflex;
			if (slice) {
				FreeSlice::Begin(FreeSlice::Window::Reflex);
				FreeSlice::Run();
			}
			const auto reflexStart = std::chrono::steady_clock::now();
			Streamline::GetSingleton()->ReflexSleepRender(reflex);
			if (reflex)
				FrameLimiter::NoteStart();
			PresentTrace::Current().reflexSleepMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - reflexStart).count();
			if (slice)
				FreeSlice::End();
		}
		// The engine's message loop skips Main::Update for a deactivated game and sleeps 50 ms a pass. The last snapshot is rendered at that
		// pace.
		if (t_renderThread) {
			static bool s_inactive = false;
			const bool inactive = g_deactivated.load(std::memory_order_acquire);
			if (inactive != std::exchange(s_inactive, inactive))
				logger::info("[ORG native] render thread: the game is {}", inactive ? "deactivated; rendering every 50 ms, as the engine's loop passes" : "active again");
			if (inactive) {
				constexpr double kInactiveMs = 50.0;
				// Queued driver frees run first; the sleep is shorter by what they took.
				double sliceMs = 0.0;
				if (FreeSlice::On()) {
					FreeSlice::Begin(FreeSlice::Window::Inactive, kInactiveMs);
					FreeSlice::Run();
					sliceMs = FreeSlice::End();
				}
				if (const double rest = kInactiveMs - sliceMs; rest >= 1.0)
					::Sleep(static_cast<DWORD>(rest));
			}
		}
		PresentTrace::Current().startNs = Util::ClockNs();
		using End = void (*)(RE::BSGraphics::Renderer*);
		static REL::Relocation<End> end{ REL::RelocationID(75461, 77246) };
		// No lock is needed: other producers park the render thread before they begin a frame.
		Frame::Driver::StartRendererFrame();
		const auto& snapshot = Snapshot::Current();
		const auto* payload = snapshot ? PayloadOf(*snapshot) : nullptr;
		if (!payload)
			RenderGraph::Fatal("native render half", fmt::format("the adopted snapshot {} has no routed frame payload", snapshot ? snapshot->id : 0));
		const bool engineCode = payload->volumetricLighting || payload->interfaceInline;
		if (engineCode) {
			lock(renderer);
			Frame::Driver::EngineBegin(renderer, 0);
			unlock(renderer);
		} else
			Bodies::Begin();
		globals::state->BeginRender();
		// The face tint bakes' render half, where Main::DrawFrame called FaceGen::UpdatePending.
		Snapshot::FaceTint::RenderFrame();
		g_stats.renders.fetch_add(1, std::memory_order_relaxed);
		if (Snapshot::Render().repeat)
			g_stats.repeats.fetch_add(1, std::memory_order_relaxed);
		Scene::RecordRouted(payload->prepared);
		// A routed frame is a world frame, whose chain ends in kFRAMEBUFFER.
		constexpr auto uiTarget = RE::RENDER_TARGET::kFRAMEBUFFER;
		if (engineCode)
			lock(renderer);
		if (payload->volumetricLighting) {
			using RenderEffect = void (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
			static REL::Relocation<RenderEffect> renderEffect{ REL::RelocationID(99025, 105676) };
			renderEffect(RE::ImageSpaceManager::GetSingleton(), 0x22, payload->volumetricTarget, 0, 0);
		}
		if (payload->interfaceInline) {
			// As DrawFrame would call it.
			using DrawInterface = void (*)(RE::UI*);
			static REL::Relocation<DrawInterface> drawInterface{ REL::RelocationID(79947, 82084) };
			const auto redirect = InterfaceRedirect();
			(redirect ? redirect : drawInterface.get())(RE::UI::GetSingleton());
		} else
			Scaleform::ReplaySnapshotUi(*snapshot, uiTarget);
		// Before End: other plugins' hooks in it go to the game thread.
		EndTimerHooks::Adopt();
		if (t_renderThread)
			PluginPresents::Adopt();
		// End's body touches only render-owned memory, so it needs no lock of its own. It is always the engine's own, so other plugins'
		// hooks in it run.
		EndWait::Entered();
		end(renderer);
		if (engineCode)
			unlock(renderer);
		PluginPresents::EndRender();
		t_routedRender = outer;
	}

	void Superseded(const Snapshot::FrameSnapshot& a_old, const Snapshot::FrameSnapshot& a_fresh)
	{
		const auto* old = PayloadOf(a_old);
		const auto* fresh = PayloadOf(a_fresh);
		if (old)
			sceneClient.ticketSuperseded(old->prepared.sceneTicket, fresh ? fresh->prepared.sceneTicket : nullptr);
	}

	namespace
	{
		// The newest client size that ApplyWindowResize has not taken: the width in the low word, 0 for none.
		std::atomic<std::uint64_t> g_windowSize{ 0 };
	}

	void NoteWindowResize(RE::BSGraphics::Renderer* a_renderer)
	{
		RECT client{};
		const auto window = reinterpret_cast<HWND>(a_renderer->GetRuntimeData().renderWindows[0].hWnd);
		if (!::GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
			return;
		const auto width = static_cast<std::uint32_t>(client.right), height = static_cast<std::uint32_t>(client.bottom);
		// The render target manager's screen size, which Begin's body set from the client area. SceneGraph::SetFOV takes the world camera's
		// aspect ratio from it.
		struct ScreenSize
		{
			std::uint32_t width, height, format;
			bool flag;
		};
		Global<ScreenSize>(REL::RelocationID(524970, 411451)) = { width, height, 0x1C, false };
		g_windowSize.store(std::uint64_t(width) | (std::uint64_t(height) << 32), std::memory_order_release);
	}

	void ApplyWindowResize()
	{
		const auto size = g_windowSize.exchange(0, std::memory_order_acquire);
		if (!size)
			return;
		const auto width = static_cast<std::uint32_t>(size), height = static_cast<std::uint32_t>(size >> 32);
		if (Targets::Resize(width, height))
			Presentation::Get().ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN);
	}

	void OnAdopted()
	{
		if (!t_routedRender)
			return;
		// This Begin's revision adopts the ticket's scene (a repeat adopts nothing).
		const auto& snapshot = Snapshot::Current();
		if (const auto* payload = snapshot ? PayloadOf(*snapshot) : nullptr)
			sceneClient.expectTicket(payload->prepared.sceneTicket);
	}

	namespace
	{
		/** @brief Renderer::Begin's jitter call without Upscaling: the world draws at the display's size, with TAA's jitter while the game
		*  has TAA on. */
		struct FrameJitter
		{
			static void thunk(RE::BSGraphics::State* a_state)
			{
				func(a_state);
				Snapshot::FrameCamera::BeginRender(Engine::PostChain::UpdateJitter(a_state));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallFrameCamera()
	{
		if (!globals::features::upscaling.loaded)
			stl::write_thunk_call<FrameJitter>(Util::VersionedRelocation::RendererBeginJitterCall());
	}

	void InstallHooks()
	{
		if (const char* missing = sceneClient.Missing())
			RenderGraph::Fatal("native render thread", fmt::format("the scene renderer did not set its callback {}", missing));
		stl::detour_thunk<DrawFrame>(REL::RelocationID(35556, 36555));
		stl::detour_thunk<SetActive>(REL::RelocationID(35598, 36606));
		const auto windowApply = REL::RelocationID(75454, 77239).address();
		stl::write_thunk_call<WindowShow, 6>(windowApply + REL::Relocate(0x132, 0x121));
		stl::write_thunk_call<WindowPosition, 6>(windowApply + REL::Relocate(0x164, 0x14B));
		if (!DrawFrame::func.address())
			RenderGraph::Fatal("native render thread", "Main::DrawFrame could not be hooked, so its frames could not park the render thread");
		EndTimerHooks::Install();
		EndCallHook::Install();
	}

	void RunEndCallHook()
	{
		EndCallHook::Run();
	}

	void RunEndTimerHooks()
	{
		EndTimerHooks::RunAtUpdateEnd();
	}

	void OnPublished()
	{
		if (!Gate().StartOrResume())
			return;
		std::thread(&Loop).detach();
		logger::info("[ORG native] render thread: started at the first routed update; it renders the published snapshots from here on");
	}

	void Park()
	{
		if (t_renderThread || Gate().Stands())
			return;
		const auto start = std::chrono::steady_clock::now();
		Gate().Park();
		// Another thread presents meanwhile, so the render thread's waits are measured again once it resumes.
		FreeSlice::ResetHistory();
		CountWait(Wait::Park, std::chrono::steady_clock::now() - start);
	}

	void StopForClose(const std::function<void()>& a_work)
	{
		Gate().ParkForClose();
		a_work();
		Gate().EndClose();
	}

	void EnterDialog()
	{
		if (t_renderThread)
			Gate().EnterDialog();
	}

	void LeaveDialog()
	{
		if (t_renderThread)
			Gate().LeaveDialog();
	}

	bool Running()
	{
		return Gate().Running();
	}

	void CountWait(Wait a_wait, std::chrono::steady_clock::duration a_duration)
	{
		Util::AtomicMax(g_stats.waitMaxUs[static_cast<std::size_t>(a_wait)],
			static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(a_duration).count()));
	}

	bool OnRenderThread()
	{
		return t_renderThread;
	}

	bool IsForeignPresent()
	{
		if (t_renderThread || t_routedRender)
			return false;
		// GameFrame's redirect call is never inside a frame of this thread. Elsewhere a producer that presents its own frame owns rendering
		// since the frame began.
		return t_interfaceRedirect || !FrameAnchors::IsRenderOwner();
	}

	void ServeForeignPresent()
	{
		ZoneScopedN("CS.Native.ForeignPresent");
		static std::once_flag s_logged;
		std::call_once(s_logged, [] {
			logger::info("[ORG native] another plugin presents from thread {} beside the render thread: its draws go to the next frame, and the present ends none",
				::GetCurrentThreadId());
		});
		Tripwire::ForeignDraws::EndThreadFrame();
		// Lockstep has no render thread to present meanwhile.
		if (RenderGraph::Mode::Lockstep())
			return;
		auto& presents = g_presents;
		std::unique_lock lock(presents.mutex);
		const auto seen = presents.count;
		presents.changed.wait_for(lock, std::chrono::milliseconds(100), [&] { return presents.count != seen; });
	}

	void NotePresentEntered()
	{
		if (!t_renderThread || EndWait::g_entered == EndWait::Clock::time_point{})
			return;
		const auto entered = std::exchange(EndWait::g_entered, {});
		const double waitMs = std::chrono::duration<double, std::milli>(EndWait::Clock::now() - entered).count();
		TracyPlot("CS.Native.EndWaitMs", waitMs);
		PresentTrace::Current().endWaitMs = static_cast<float>(waitMs);
		if (EndWait::On())
			EndWait::g_mover.OnFrame(waitMs);
	}

	void NotePresented()
	{
		{
			std::lock_guard lock(g_presents.mutex);
			++g_presents.count;
		}
		g_presents.changed.notify_all();
	}

	bool InRoutedRender()
	{
		return t_routedRender;
	}

	std::string TakeStatsLine()
	{
		static constexpr std::array<const char*, static_cast<std::size_t>(Wait::Count)> kWaitNames{ "update cap", "frame jobs", "Reflex sleep",
			"Renderer::Lock", "render thread's park" };
		std::string waits;
		for (std::size_t i = 0; i < kWaitNames.size(); ++i)
			waits += fmt::format("{}{} {:.2f} ms", i ? ", " : "", kWaitNames[i], static_cast<double>(g_stats.waitMaxUs[i].exchange(0)) / 1000.0);
		return fmt::format("[ORG native] routed updates: {}, {} on Main::DrawFrame; {} routed renders, {} of them repeats; longest waits: {}",
			g_stats.routed.exchange(0), g_stats.unrouted.exchange(0), g_stats.renders.exchange(0), g_stats.repeats.exchange(0), waits);
	}
}
