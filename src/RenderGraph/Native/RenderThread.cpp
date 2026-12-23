// Native's routed game updates and their render half. See RenderThread.h.
// Main::DrawFrame (AE 1.6.1170 0x140643c00 id 36555, SE 1.5.97 0x1405b1020 id 35556): the order the game frame and the render half
// follow.

#include "RenderGraph/Native/RenderThread.h"

#include "RenderGraph/Native/SceneClient.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "RenderGraph/Native/EndWaitMover.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Scheduling/EngineTrace.h"
#include "Utils/Switches.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"

#include "Globals.h"
#include "Utils/FrameTiming.h"
#include "Utils/UProfWindow.h"
#include "Utils/Runtime.h"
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

		/** @brief a_snapshot's routed frame payload, or null when it carries none. */
		const FramePayload* PayloadOf(const Snapshot::FrameSnapshot& a_snapshot)
		{
			return static_cast<const FramePayload*>(a_snapshot.nativeFrame.get());
		}

		thread_local bool t_routedRender = false;
		thread_local bool t_renderThread = false;
		thread_local bool t_interfaceRedirect = false;
		thread_local bool t_preDisplay = false;

		/**
		 * @brief The target of Main::DrawFrame's DrawInterface call (SE +0x3AB, AE +0x371), when another plugin redirected it (PGLite
		 * draws its menu there). Null when the call goes to DrawInterface itself or is not a call.
		 */
		using DrawInterfaceCall = void (*)(RE::UI*);
		DrawInterfaceCall InterfaceRedirect()
		{
			static const auto site = REL::RelocationID(35556, 36555).address() + REL::Relocate(0x3AB, 0x371);
			static const auto drawInterface = REL::RelocationID(79947, 82084).address();
			const auto target = Util::VersionedRelocation::GetCallTarget(site);
			return target && target != drawInterface ? reinterpret_cast<DrawInterfaceCall>(target) : nullptr;
		}

		/** @brief The render thread and its park handshake. */
		struct Thread
		{
			std::mutex mutex;
			std::condition_variable changed;
			bool started = false;
			bool parkAsked = false;  // a producer asked the render thread to stop after its frame
			bool parked = false;     // the render thread stopped (or has not rendered yet)
			std::atomic<bool> running{ false };
			// Parks by producer since the last line, and the producers' wait.
			std::uint64_t parks = 0;
			std::array<std::uint64_t, static_cast<std::size_t>(ParkReason::Count)> parksBy{};
			double parkWaitMs = 0.0, parkWaitMaxMs = 0.0;
		};

		/** @brief The real presents, for the threads in ServeForeignPresent. */
		struct Presents
		{
			std::mutex mutex;
			std::condition_variable changed;
			std::uint64_t count = 0;
		};
		Presents& g_presents = *new Presents;  // never destroyed: the render thread runs until the process ends

		Thread& Get()
		{
			static auto* thread = new Thread;  // never destroyed: the thread runs until the process ends
			return *thread;
		}

		void Loop()
		{
			t_renderThread = true;
			::SetThreadDescription(::GetCurrentThread(), L"CS native render thread");
			// Above normal: it is the frame's critical path and outranks the preparation workers.
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
			// Its Begins adopt the newest published snapshot and publish no frame-only one.
			const Frame::Driver::GameSnapshotRenderScope scope;
			auto& thread = Get();
			for (;;) {
				{
					std::unique_lock lock(thread.mutex);
					if (thread.parkAsked) {
						const StallProbe::RenderScope probe(StallProbe::RenderPart::Park);
						// Another thread drives the host while this one is parked: no late recording may still run.
						RenderGraphRuntime::Get().JoinLateRecording();
						thread.parked = true;
						thread.running.store(false, std::memory_order_release);
						thread.changed.notify_all();
						thread.changed.wait(lock, [&] { return !thread.parkAsked; });
						thread.parked = false;
						thread.running.store(true, std::memory_order_release);
					}
				}
				RenderHalf();
			}
		}

		/**
		 * @brief Other plugins' hooks on Renderer::End's first call (+0x9 in both runtimes), the frame timer's start (SE 101780 /
		 * AE 109135). Plugins hook it for a call once a frame at the present: ImGui menus (Open Animation Replacer, dMenu, PhotoMode,
		 * wheeler, PrismaUI) and plugins that do game work there (BobbingFramework updates its bobbing through Havok). Unrouted, End
		 * runs on the game thread at the end of Main::DrawFrame, where those hooks expect to run. A routed render's End runs on the
		 * render thread beside the game thread's next update, where game work races the game (a coc's cell load).
		 *
		 * So the render owner takes the site (Adopt, before each routed render's End): the call goes to EndCall, and whatever the site
		 * held instead is kept as a hook target. On the render thread EndCall starts the timer only. The game thread runs the hooks at
		 * the routed update's end (RunAtUpdateEnd), where Main::DrawFrame would have called End, and their D3D11 work goes to its
		 * deferred context (ForeignDraws), composited at a present. An End on any other thread (Main::DrawFrame's, the loading
		 * screen's) runs them in place, as the site would. A plugin that hooks the site later is taken at the next Adopt: its hook
		 * leads on to EndCall, which goes on to the target before it.
		 */
		namespace PresentHooks
		{
			using Call = void (*)(std::int32_t);
			constexpr std::size_t kMaxHooks = 16;
			// Not in a run of the hooks on this thread (t_next).
			constexpr std::ptrdiff_t kNoRun = PTRDIFF_MIN;

			// The site's targets in place of EndCall, oldest first. The first leads down to the timer's start, each later one to EndCall.
			std::array<std::atomic<Call>, kMaxHooks> g_hooks{};
			std::atomic<std::size_t> g_count{ 0 };
			// The site's call target once it is CS's (a trampoline into EndCall).
			std::uintptr_t g_ownTarget = 0;
			// In a run of the hooks: the index of the target EndCall goes on to, -1 for the timer's start. kNoRun outside a run.
			thread_local std::ptrdiff_t t_next = kNoRun;
			// In RunAtUpdateEnd: the timer's start does nothing, since the render thread starts it for the frame.
			thread_local bool t_atUpdateEnd = false;

			std::uintptr_t Site() { return REL::RelocationID(75461, 77246).address() + 0x9; }

			/** @brief Who a hook target belongs to, past an SKSE trampoline's jmp [rip+0] into the hook. */
			std::string Owner(std::uintptr_t a_target)
			{
				const auto* code = reinterpret_cast<const std::uint8_t*>(a_target);
				if (code[0] == 0xFF && code[1] == 0x25)
					a_target = *reinterpret_cast<const std::uintptr_t*>(code + 6 + *reinterpret_cast<const std::int32_t*>(code + 2));
				return RenderGraph::Engine::Tripwire::DescribeCaller(reinterpret_cast<const void*>(a_target));
			}

			/** @brief The frame timer's start, detoured: nothing in a run at the update's end. */
			struct TimerStart
			{
				static void thunk(std::int32_t a_timer)
				{
					if (!t_atUpdateEnd)
						func(a_timer);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief The newest of a_count targets, which leads down through the older ones to the timer's start. */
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
					// A hook taken after another led on to CS's call: the target before it, or the timer below the oldest.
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

			/** @brief Render owner, before End: CS's call at the site, with what held it instead kept as a hook target. */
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

			/** @brief Game thread, a routed update's end: the hooks, without the timer's start. */
			void RunAtUpdateEnd()
			{
				const auto count = g_count.load(std::memory_order_acquire);
				if (!count)
					return;
				ZoneScopedN("CS.Native.PresentHooks");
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
		 * @brief Other plugins' hooks on Main::DrawFrame's call of Renderer::End (SE 35556 +0x596, AE 36555 +0x601). Plugins count frames
		 * there. Hitch Hunter spreads the actors' 3D rebuilds that way: until its count moves on, it puts each rebuild task back in the
		 * engine's queue whenever the queue runs. Each waiting task holds a reference to its actor, and an actor's count has 10 bits: at
		 * 1024 it wraps to 0 and the engine destroys the actor while it is in use.
		 *
		 * A routed update runs no DrawFrame, so the game thread runs the hook at the update's end. The hook goes on to Renderer::End,
		 * which returns at once there: the render half runs the frame's End, and RunPresentHooks the hooks inside it.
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
						PresentHooks::Owner(target));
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
				return s_on;
			}

			void Sleep()
			{
				const double sleepMs = On() ? g_mover.SleepMs() : 0.0;
				TracyPlot("CS.Native.MovedEndWaitMs", sleepMs);
				if (sleepMs <= 0.0)
					return;
				ZoneScopedN("CS.Native.MovedEndWait");
				const auto until = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(sleepMs));
				// Queued driver frees run first, in the sleep's known length; the sleep is shorter by what they took.
				if (FreeSlice::On()) {
					FreeSlice::Begin(FreeSlice::Window::Limiter, sleepMs);
					FreeSlice::Run();
					FreeSlice::End();
				}
				const auto start = Clock::now();
				// The timer may wake late by up to about a millisecond: the rest is spun.
				constexpr auto kSpin = std::chrono::milliseconds(1);
				if (until - start > kSpin) {
					static const HANDLE timer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
					LARGE_INTEGER due{};  // relative, in 100 ns units
					due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(until - kSpin - start).count() / 100;
					if (timer && ::SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
						::WaitForSingleObject(timer, INFINITE);
				}
				while (Clock::now() < until)
					YieldProcessor();
				FrameTiming::AddWaitMs(sleepMs);
			}

			void Entered()
			{
				if (t_renderThread)
					g_entered = Clock::now();
			}
		}

		// Main::SetActive's flag (Main +0x13), published by its writer for the render thread.
		std::atomic<bool> g_deactivated{ false };

		/** @brief Main::SetActive (SE 35598, AE 36606), on the window's thread: publishes whether the game is deactivated. */
		struct SetActive
		{
			static void thunk(RE::Main* a_main, bool a_active)
			{
				func(a_main, a_active);
				g_deactivated.store(!a_main->GetRuntimeData().gameActive, std::memory_order_release);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::DrawFrame (SE 35556, AE 36555): a producer that renders on the game thread parks the render thread first. */
		struct DrawFrame
		{
			static void thunk(RE::Main* a_main)
			{
				Park(ParkReason::DrawFrame);
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The window calls of the engine's window apply (SE 75454 / AE 77239), which Renderer::Begin's body makes in full screen
		 * when the swap chain is not (always in native, which presents borderless), in renders that run engine code. On the render
		 * thread they would send to the game thread's window and wait for it, while the game thread may wait for Renderer::Lock, which
		 * the render thread holds: a deadlock. There they are posted to the window's thread instead.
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

		/** @brief a_reason's name in the stats line. */
		const char* ParkReasonName(ParkReason a_reason)
		{
			switch (a_reason) {
			case ParkReason::DrawFrame:
				return "Main::DrawFrame";
			case ParkReason::LoadingScreen:
				return "loading screen";
			case ParkReason::MovieTick:
				return "movie";
			case ParkReason::Interface:
				return "interface";
			case ParkReason::UnrenderedUpdate:
				return "unrendered update";
			default:
				return "unknown";
			}
		}

		/** @brief Why a render runs engine code and takes Renderer::Lock. */
		enum class EngineReason : std::uint8_t
		{
			VolumetricLighting,  // the console's TVL flags
			Interface,           // the interface drawn inline, on the producer
			Count
		};

		struct Stats
		{
			std::atomic<std::uint64_t> routed{ 0 }, unrouted{ 0 }, interfaceInline{ 0 }, renders{ 0 };
			// Renders of a snapshot no render took before (fresh), and the time from its publish to that render's adoption and end, in us.
			std::atomic<std::uint64_t> fresh{ 0 }, adoptUs{ 0 }, adoptMaxUs{ 0 }, endUs{ 0 }, endMaxUs{ 0 };
			// The render halves' own time, and each wait's total and longest, in us.
			std::atomic<std::uint64_t> renderUs{ 0 };
			// How long a render half holds Renderer::Lock at a time: game-thread engine code that takes it waits up to that.
			std::atomic<std::uint64_t> heldUs{ 0 }, heldMaxUs{ 0 };
			std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(EngineReason::Count)> engineRenders{};
			std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Wait::Count)> waitUs{}, waitMaxUs{};
		} g_stats;

		std::uint64_t Micros(std::chrono::steady_clock::duration a_duration)
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(a_duration).count());
		}

		void AddMax(std::atomic<std::uint64_t>& a_total, std::atomic<std::uint64_t>& a_max, std::uint64_t a_us)
		{
			a_total.fetch_add(a_us, std::memory_order_relaxed);
			for (auto most = a_max.load(std::memory_order_relaxed); a_us > most && !a_max.compare_exchange_weak(most, a_us, std::memory_order_relaxed);) {}
		}

		/** @brief The thread's scrap heap (MemoryManager::GetThreadScrapHeap), marked before the world and released after it. */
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
	}

	namespace
	{
		/**
		* @brief Renderer::Begin's body (SE 75460, AE 77245) as a routed render needs it, without Renderer::Lock. The engine code that
		* takes the lock on other threads (BGSDecalManager's update, the task pool's texture purge, the save screenshot, cell purges)
		* touches the engine's context, its targets and its device. A routed render touches none of them, so it needs no lock. A render
		* that runs engine code (volumetric lighting, the interface drawn inline) takes the lock and the engine's own bodies. A window
		* resize never reaches Begin's body in native: NoteWindowResize and ApplyWindowResize do its work.
		*/
		namespace Bodies
		{
			bool& InFrame() { return Global<bool>(525009, 411490); }

			/**
			* @brief Begin's body without the lock: the frame flag, the jitter call (CS's Main_UpdateJitter hooks sit on it: Upscaling's or
			* HDR's frame start, CS's jitter and the frame camera) and the shadow state's reset. Left out: the context's ClearState and its
			* constant buffer 12, since a routed render draws nothing through the engine's context (a render that does runs the engine's
			* body), and the current window and screen size, which only a resize changes (NoteWindowResize).
			*/
			void Begin()
			{
				InFrame() = true;
				// The call Upscaling.cpp and HDRDisplay.cpp hook.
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

	namespace
	{
		/** @brief Before a routed render's End: other plugins' hooks on its timer call and on the present go to the game thread. */
		void AdoptPluginHooks()
		{
			PresentHooks::Adopt();
			if (t_renderThread)
				PluginPresents::Adopt();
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
		if (!Native::Active() || !Scene::Owns())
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
		// The menus' PreDisplay (SE 79948, AE 82085): UI game logic.
		using PreDisplay = void (*)(RE::UI*);
		static REL::Relocation<PreDisplay> preDisplay{ REL::RelocationID(79948, 82085) };
		{
			const StallProbe::SlowScope slow("game frame: menus' PreDisplay");
			t_preDisplay = true;
			preDisplay(ui);
			t_preDisplay = false;
		}
		// The world branch: no menu freezes the background (the snapshot's kind) and the player has 3D.
		Global<bool>(516934, 403436) = false;  // gIsInMenuMode2
		{
			const ScrapHeapScope scrap;
			// WorldPtToScreenPt3's camera (SE 50744, AE 51639) from the world scene graph's camera.
			using SetScreenCamera = void (*)(RE::NiCamera*);
			static REL::Relocation<SetScreenCamera> setScreenCamera{ REL::RelocationID(50744, 51639) };
			setScreenCamera(RE::Main::WorldRootCamera());
			const StallProbe::SlowScope slow("game frame: scene prepare");
			payload->prepared = Scene::PrepareRouted(a_main, a_snapshot);
		}
		// Volumetric lighting's RenderEffect (the console's TVL flags) and its target, read here; the render half draws it.
		if (Global<const bool>(528190, 415135) && Global<const bool>(528189, 415134)) {
			payload->volumetricLighting = true;
			payload->volumetricTarget = Global<const std::int32_t>(513720, 391674) == 0 ? 0x4D : 0x4F;
		}
		// The frame jobs, and the UI jobs' wait (SE 34551 / AE 35406, SE 68167 / AE 69516).
		// The first compares its whole argument with the serving thread's state (1: the frame jobs run).
		using ServingStateIs = bool (*)(std::uint32_t);
		static REL::Relocation<ServingStateIs> servingStateIs{ REL::RelocationID(34551, 35406) };
		using WaitForJobTask = void (*)(std::uint32_t, std::uint32_t);
		static REL::Relocation<WaitForJobTask> waitForJobTask{ REL::RelocationID(68167, 69516) };
		if (servingStateIs(1)) {
			ZoneScopedN("CS.Native.GameFrame.JobWait");
			const StallProbe::SlowScope slow("game frame: UI job wait");
			const Scheduling::EngineTrace::Scope traced(Scheduling::EngineTrace::Part::UiJobWait);
			const auto start = std::chrono::steady_clock::now();
			waitForJobTask(0, 2);
			CountWait(Wait::FrameJobs, std::chrono::steady_clock::now() - start);
		}
		// The interface: recorded alone, without render state. A menu that pauses, the map, a book and a menu with a 3D scene draw their
		// scenes, copies and effects between the displays, so the render half calls DrawInterface itself, on the render owner.
		if (Scaleform::RecordsUiOnly(a_snapshot)) {
			const StallProbe::SlowScope slow("game frame: interface record");
			Scaleform::ProduceUi(ui);
			// A routed frame runs no DrawFrame, so another plugin's redirect of its interface call (an ImGui menu drawn on the engine's
			// context) is called here. The interface itself is recorded above: the redirect's own call of DrawInterface returns at once.
			if (const auto redirect = InterfaceRedirect()) {
				t_interfaceRedirect = true;
				redirect(ui);
				t_interfaceRedirect = false;
			}
		} else {
			payload->interfaceInline = true;
			g_stats.interfaceInline.fetch_add(1, std::memory_order_relaxed);
		}
		// The save screenshot request (SE 35888, AE 36859), with the player's 3D. No menu freezes the background, so the frozen frame's
		// requests (36858, 36857) are not asked.
		if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->GetParentCell() && player->Get3D2()) {
			using Request = void (*)();
			static REL::Relocation<Request> request{ REL::RelocationID(35888, 36859) };
			request();
		}
		// The world scene graph's upkeep (SE 74986, AE 76748) and the render passes' returns (SE 100722, AE 107502).
		using SceneGraphUpkeep = void (*)(RE::NiNode*);
		static REL::Relocation<SceneGraphUpkeep> sceneGraphUpkeep{ REL::RelocationID(74986, 76748) };
		{
			const StallProbe::SlowScope slow("game frame: scene graph upkeep");
			sceneGraphUpkeep(RE::Main::WorldRootNode());
		}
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
		std::chrono::steady_clock::time_point locked{};
		const auto lock = [&](RE::BSGraphics::Renderer* a_renderer) {
			ZoneScopedN("CS.Native.RenderLock");
			const auto asked = std::chrono::steady_clock::now();
			engineLock(a_renderer);
			locked = std::chrono::steady_clock::now();
			CountWait(Wait::RenderLock, locked - asked);
		};
		const auto release = [&](RE::BSGraphics::Renderer* a_renderer) {
			unlock(a_renderer);
			AddMax(g_stats.heldUs, g_stats.heldMaxUs, Micros(std::chrono::steady_clock::now() - locked));
		};
		// The present's pacing waits for the GPU (the previous present, the frame latency's work). It runs before the adoption, so the
		// render takes the newest snapshot once the GPU has room for it, and before any lock, so game-thread engine code that takes the
		// lock does not wait too. The present's own pacing then finds nothing left to wait for.
		{
			const StallProbe::RenderScope probe(StallProbe::RenderPart::Pace);
			const auto paceStart = std::chrono::steady_clock::now();
			Native::PacePresent();
			FrameTiming::AddWaitMs(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - paceStart).count());
		}
		// Reflex's sleep paces renders (the frame limit, low-latency mode) and comes before the adoption, so the render takes the newest
		// snapshot when it wakes. Other limiters' waits, moved here from End, come first: Reflex marks the frame's start after its sleep.
		if (t_renderThread) {
			const StallProbe::RenderScope probe(StallProbe::RenderPart::Reflex);
			EndWait::Sleep();
			// Reflex's wake time is absolute: queued driver frees run first, in a budget under the sleeps it predicts, and the sleep is
			// shorter by what they took.
			const bool slice = FreeSlice::On() && Streamline::GetSingleton()->ReflexSleepsRender();
			if (slice) {
				FreeSlice::Begin(FreeSlice::Window::Reflex);
				FreeSlice::Run();
			}
			Streamline::GetSingleton()->ReflexSleepRender();
			if (slice)
				FreeSlice::End();
		}
		// A deactivated game (Main::SetActive(false), which bAlwaysActive prevents) draws nothing: the engine's message loop skips
		// Main::Update and sleeps 50 ms a pass. The render thread renders the last snapshot at that pace instead of at full rate.
		if (t_renderThread) {
			static const bool s_pace = !Switches::Off("CS_NATIVE_INACTIVE_PACE");
			static bool s_inactive = false;
			const bool inactive = s_pace && g_deactivated.load(std::memory_order_acquire);
			if (inactive != std::exchange(s_inactive, inactive))
				logger::info("[ORG native] render thread: the game is {}", inactive ? "deactivated; rendering every 50 ms, as the engine's loop passes" : "active again");
			if (inactive) {
				const StallProbe::RenderScope probe(StallProbe::RenderPart::Reflex);
				constexpr double kInactiveMs = 50.0;
				// Queued driver frees run first, in the pace's known length; the sleep is shorter by what they took.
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
		const auto start = std::chrono::steady_clock::now();
		using End = void (*)(RE::BSGraphics::Renderer*);
		static REL::Relocation<End> end{ REL::RelocationID(75461, 77246) };
		// CS's frame start: claim, adoption, OnAdopted, OnBegin. Without Renderer::Lock: the other producers park the render thread
		// before they begin a frame, so Begins never overlap.
		{
			const StallProbe::RenderScope probe(StallProbe::RenderPart::Adopt);
			Frame::Driver::StartRendererFrame();
		}
		StallProbe::MarkRender(StallProbe::RenderMark::Adopted);
		const auto adopted = std::chrono::steady_clock::now();
		const auto& snapshot = Snapshot::Current();
		const auto* payload = snapshot ? PayloadOf(*snapshot) : nullptr;
		if (!payload)
			RenderGraph::Fatal("native render half", fmt::format("the adopted snapshot {} has no routed frame payload", snapshot ? snapshot->id : 0));
		// Renderer::Lock covers only renders that run engine code: volumetric lighting and the interface drawn inline. The engine code
		// that takes the lock on other threads (BGSDecalManager's update, AE 15220, the task pool) then waits for at most Begin's body and
		// the frame's end. Every other render takes no lock, a resize's included (ApplyWindowResize).
		const auto engineReason = payload->volumetricLighting ? EngineReason::VolumetricLighting :
		                          payload->interfaceInline    ? EngineReason::Interface :
		                                                        EngineReason::Count;
		const bool engineCode = engineReason != EngineReason::Count;
		std::optional<StallProbe::RenderScope> part(std::in_place, StallProbe::RenderPart::Begin);
		if (engineCode) {
			g_stats.engineRenders[static_cast<std::size_t>(engineReason)].fetch_add(1, std::memory_order_relaxed);
			lock(renderer);
			Frame::Driver::EngineBegin(renderer, 0);
			release(renderer);
		} else
			Bodies::Begin();
		// Native: the face tint bakes' render half, where Main::DrawFrame called FaceGen::UpdatePending.
		Snapshot::FaceTint::RenderFrame();
		g_stats.renders.fetch_add(1, std::memory_order_relaxed);
		const bool fresh = !Snapshot::Render().repeat;
		if (fresh) {
			g_stats.fresh.fetch_add(1, std::memory_order_relaxed);
			AddMax(g_stats.adoptUs, g_stats.adoptMaxUs, Micros(adopted - snapshot->published));
		}
		part.emplace(StallProbe::RenderPart::Record);
		Scene::RecordRouted(payload->prepared);
		StallProbe::MarkRender(StallProbe::RenderMark::Recorded);
		part.emplace(StallProbe::RenderPart::Interface);
		// The interface's target: a routed frame is a world frame, whose chain ends in kFRAMEBUFFER. So does volumetric lighting's copy.
		constexpr auto uiTarget = RE::RENDER_TARGET::kFRAMEBUFFER;
		if (engineCode) {
			lock(renderer);
			if (payload->volumetricLighting) {
				using RenderEffect = void (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
				static REL::Relocation<RenderEffect> renderEffect{ REL::RelocationID(99025, 105676) };
				renderEffect(RE::ImageSpaceManager::GetSingleton(), 0x22, payload->volumetricTarget, 0, 0);
			}
			if (payload->interfaceInline) {
				// Through another plugin's redirect of DrawFrame's interface call, as DrawFrame would call it.
				using DrawInterface = void (*)(RE::UI*);
				static REL::Relocation<DrawInterface> drawInterface{ REL::RelocationID(79947, 82084) };
				const auto redirect = InterfaceRedirect();
				(redirect ? redirect : drawInterface.get())(RE::UI::GetSingleton());
			} else
				Scaleform::ReplaySnapshotUi(*snapshot, uiTarget);
			part.emplace(StallProbe::RenderPart::End);
			AdoptPluginHooks();
			EndWait::Entered();
			end(renderer);
			release(renderer);
		} else {
			Scaleform::ReplaySnapshotUi(*snapshot, uiTarget);
			part.emplace(StallProbe::RenderPart::End);
			AdoptPluginHooks();
			// Renderer::End without the lock. Its body touches only render-owned memory: its frame timer, bLockFramerate's wait, the
			// present through CS's Present hook and the frame flag Begin set. The frame counter's increment is removed (SideEffects).
			// It is always the engine's own, so other plugins' hooks anywhere in it run. EndWait moves what they wait there.
			EndWait::Entered();
			end(renderer);
		}
		part.reset();
		PluginPresents::EndRender();
		const auto ended = std::chrono::steady_clock::now();
		g_stats.renderUs.fetch_add(Micros(ended - start), std::memory_order_relaxed);
		if (fresh)
			AddMax(g_stats.endUs, g_stats.endMaxUs, Micros(ended - snapshot->published));
		t_routedRender = outer;
	}

	void Superseded(const Snapshot::FrameSnapshot& a_old, const Snapshot::FrameSnapshot& a_fresh)
	{
		const auto* old = PayloadOf(a_old);
		const auto* fresh = PayloadOf(a_fresh);
		if (old && fresh)
			sceneClient.ticketSuperseded(old->prepared.sceneTicket, fresh->prepared.sceneTicket);
	}

	void NoteWindowResize(RE::BSGraphics::Renderer* a_renderer)
	{
		RECT client{};
		if (!::GetClientRect(Access::Field<HWND>(a_renderer, 0x58), &client) || client.right <= 0 || client.bottom <= 0)
			return;
		const auto width = static_cast<std::uint32_t>(client.right), height = static_cast<std::uint32_t>(client.bottom);
		// The render target manager's screen size (SE 524970, AE 411451), which Begin's body set from the client area. Game code reads
		// it: SceneGraph::SetFOV takes the world camera's aspect ratio from it.
		struct ScreenSize
		{
			std::uint32_t width, height, format;
			bool flag;
		};
		Global<ScreenSize>(524970, 411451) = { width, height, 0x1C, false };
		Snapshot::NoteWindowResize(width, height);
	}

	void ApplyWindowResize(std::uint32_t a_width, std::uint32_t a_height)
	{
		if (Targets::Resize(a_width, a_height))
			ResizeSwapChain(a_width, a_height);
	}

	void OnAdopted()
	{
		if (!t_routedRender)
			return;
		// The adopted snapshot's DCLF ticket: this Begin's revision adopts its scene (a repeat adopts nothing).
		const auto& snapshot = Snapshot::Current();
		if (const auto* payload = snapshot ? PayloadOf(*snapshot) : nullptr)
			sceneClient.expectTicket(payload->prepared.sceneTicket);
	}

	namespace
	{
		/**
		* @brief Renderer::Begin's jitter call without Upscaling. The render frame's camera is built here, when its jitter is decided:
		* the world draws at the display's size, with TAA's jitter while the game's setting has TAA on.
		*/
		struct FrameJitter
		{
			static void thunk(RE::BSGraphics::State* a_state)
			{
				func(a_state);
				Snapshot::FrameCamera::BeginRender(Frame::PostChain::UpdateJitter(a_state), {});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallFrameCamera()
	{
		if (Native::Requested() && !globals::features::upscaling.loaded)
			stl::write_thunk_call<FrameJitter>(Util::VersionedRelocation::RendererBeginJitterCall());
	}

	void InstallHooks()
	{
		if (REL::Module::IsVR() || !Native::Requested() || !Util::Runtime::Gate("native render thread", Util::Runtime::kAll))
			return;
		stl::detour_thunk<DrawFrame>(REL::RelocationID(35556, 36555));
		stl::detour_thunk<SetActive>(REL::RelocationID(35598, 36606));
		const auto windowApply = REL::RelocationID(75454, 77239).address();
		stl::write_thunk_call<WindowShow, 6>(windowApply + REL::Relocate(0x132, 0x121));
		stl::write_thunk_call<WindowPosition, 6>(windowApply + REL::Relocate(0x164, 0x14B));
		if (!DrawFrame::func.address())
			RenderGraph::Fatal("native render thread", "Main::DrawFrame could not be hooked, so its frames could not park the render thread");
		PresentHooks::Install();
		EndCallHook::Install();
	}

	void RunEndCallHook()
	{
		EndCallHook::Run();
	}

	void RunPresentHooks()
	{
		PresentHooks::RunAtUpdateEnd();
	}

	void OnPublished()
	{
		auto& thread = Get();
		std::unique_lock lock(thread.mutex);
		if (!thread.started) {
			thread.started = true;
			thread.running.store(true, std::memory_order_release);
			std::thread(&Loop).detach();
			logger::info("[ORG native] render thread: started at the first routed update; it renders the published snapshots from here on");
			return;
		}
		if (thread.parkAsked) {
			thread.parkAsked = false;
			thread.changed.notify_all();
		}
	}

	void Park(ParkReason a_reason)
	{
		if (t_renderThread)
			return;
		auto& thread = Get();
		std::unique_lock lock(thread.mutex);
		if (!thread.started || thread.parkAsked)
			return;
		const auto start = std::chrono::steady_clock::now();
		const Scheduling::EngineTrace::Scope traced(Scheduling::EngineTrace::Part::ParkWait);
		thread.parkAsked = true;
		thread.changed.wait(lock, [&] { return thread.parked; });
		// Another thread presents meanwhile: the render thread's waits are measured again once it resumes.
		FreeSlice::ResetHistory();
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		++thread.parks;
		thread.parkWaitMs += ms;
		thread.parkWaitMaxMs = (std::max)(thread.parkWaitMaxMs, ms);
		++thread.parksBy[static_cast<std::size_t>(a_reason)];
	}

	bool Running()
	{
		return Get().running.load(std::memory_order_acquire);
	}

	void CountWait(Wait a_wait, std::chrono::steady_clock::duration a_duration)
	{
		const auto i = static_cast<std::size_t>(a_wait);
		AddMax(g_stats.waitUs[i], g_stats.waitMaxUs[i], Micros(a_duration));
	}

	bool OnRenderThread()
	{
		return t_renderThread;
	}

	bool IsForeignPresent()
	{
		if (!Native::Active() || t_renderThread || t_routedRender)
			return false;
		// GameFrame's redirect call is never inside a frame of this thread, even while the render thread is parked. Elsewhere a producer
		// that presents its own frame has parked the render thread and owns rendering.
		return t_interfaceRedirect || (Running() && !FrameAnchors::IsRenderOwner());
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
		// Lockstep has no render thread to present meanwhile: the caller's own thread draws the next frame.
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
		if (EndWait::On())
			EndWait::g_mover.OnFrame(waitMs);
	}

	void NotePresented()
	{
		if (!Native::Active())
			return;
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
		if (!Native::Active())
			return {};
		auto& thread = Get();
		std::uint64_t parks = 0;
		std::array<std::uint64_t, static_cast<std::size_t>(ParkReason::Count)> parksBy{};
		double waitMs = 0.0, maxMs = 0.0;
		{
			const std::lock_guard lock(thread.mutex);
			parks = std::exchange(thread.parks, 0);
			parksBy = std::exchange(thread.parksBy, {});
			waitMs = std::exchange(thread.parkWaitMs, 0.0);
			maxMs = std::exchange(thread.parkWaitMaxMs, 0.0);
		}
		std::string byReason;
		for (std::size_t i = 0; i < parksBy.size(); ++i)
			byReason += fmt::format("{}{} {}", i ? ", " : "", ParkReasonName(static_cast<ParkReason>(i)), parksBy[i]);
		const auto fresh = g_stats.fresh.exchange(0);
		const auto perFresh = [&](std::atomic<std::uint64_t>& a_us) { return fresh ? static_cast<double>(a_us.exchange(0)) / 1000.0 / static_cast<double>(fresh) : 0.0; };
		const double adoptMs = perFresh(g_stats.adoptUs), endMs = perFresh(g_stats.endUs);
		std::string waits;
		static constexpr std::array<const char*, static_cast<std::size_t>(Wait::Count)> kWaitNames{ "update cap", "frame jobs", "Reflex sleep",
			"Renderer::Lock" };
		for (std::size_t i = 0; i < kWaitNames.size(); ++i)
			waits += fmt::format("{}{} {:.1f} ms (at most {:.2f})", i ? ", " : "", kWaitNames[i], static_cast<double>(g_stats.waitUs[i].exchange(0)) / 1000.0,
				static_cast<double>(g_stats.waitMaxUs[i].exchange(0)) / 1000.0);
		const auto renders = g_stats.renders.exchange(0);
		std::uint64_t locked = 0;
		std::array<std::uint64_t, static_cast<std::size_t>(EngineReason::Count)> lockedBy{};
		for (std::size_t i = 0; i < lockedBy.size(); ++i)
			locked += (lockedBy[i] = g_stats.engineRenders[i].exchange(0));
		return fmt::format(
			"[ORG native] routed updates: {} routed (CS's game frame, render half from the payload), {} on Main::DrawFrame, {} with the "
			"interface drawn by the producer; {} routed renders ({} of fresh snapshots, {} repeats; render halves {:.1f} ms in all; {} took "
			"Renderer::Lock for engine code (volumetric lighting {}, interface {}), held {:.1f} ms, at most {:.2f} at once); publish to "
			"adoption {:.2f} ms average (at most {:.2f}), to the render's end {:.2f} ms (at most {:.2f}); waits: {}; render thread parked {} "
			"times ({}), the producers waited {:.2f} ms in all, at most {:.2f} ms",
			g_stats.routed.exchange(0), g_stats.unrouted.exchange(0), g_stats.interfaceInline.exchange(0), renders, fresh, renders > fresh ? renders - fresh : 0,
			static_cast<double>(g_stats.renderUs.exchange(0)) / 1000.0, locked, lockedBy[0], lockedBy[1], static_cast<double>(g_stats.heldUs.exchange(0)) / 1000.0,
			static_cast<double>(g_stats.heldMaxUs.exchange(0)) / 1000.0, adoptMs, static_cast<double>(g_stats.adoptMaxUs.exchange(0)) / 1000.0, endMs,
			static_cast<double>(g_stats.endMaxUs.exchange(0)) / 1000.0, waits, parks, byReason, waitMs, maxMs);
	}
}
