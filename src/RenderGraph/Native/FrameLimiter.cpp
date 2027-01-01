#include "RenderGraph/Native/FrameLimiter.h"

#include "Compat/Compat.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "Globals.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/PresentTrace.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Utils/Clocks.h"
#include "Utils/FrameTiming.h"
#include "Utils/Modules.h"
#include "Utils/Switches.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace RenderGraph::Engine::Native::FrameLimiter
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		std::atomic<double> g_limit{ 0.0 };
		// When the last frame was let go. Render thread.
		Clock::time_point g_last{};
		bool g_holdsRate = false;  // HoldsRate

		/** @brief Display Tweaks' replacement of Renderer::End's Present call, which waits for its limiter and then presents. */
		namespace DisplayTweaks
		{
			using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
			constexpr std::uint64_t kUnknown = ~0ull;

			std::atomic<PresentFn> g_original{ nullptr };
			// The interval in the high half.
			std::atomic<std::uint64_t> g_arguments{ kUnknown };
			thread_local bool t_inOriginal = false;

			HRESULT WINAPI Present(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
			{
				const auto arguments = g_arguments.load(std::memory_order_acquire);
				if (RenderThread::OnRenderThread() && arguments != kUnknown)
					return a_swapChain->Present(static_cast<UINT>(arguments >> 32), static_cast<UINT>(arguments));
				t_inOriginal = true;
				const HRESULT result = g_original.load(std::memory_order_acquire)(a_swapChain, a_syncInterval, a_flags);
				t_inOriginal = false;
				return result;
			}

			bool Readable(std::uintptr_t a_address, std::size_t a_size)
			{
				MEMORY_BASIC_INFORMATION page{};
				if (!a_address || !::VirtualQuery(reinterpret_cast<const void*>(a_address), &page, sizeof(page)) || page.State != MEM_COMMIT ||
					(page.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_EXECUTE)))
					return false;
				return a_address + a_size <= reinterpret_cast<std::uintptr_t>(page.BaseAddress) + page.RegionSize;
			}

			template <class T>
			T Load(std::uintptr_t a_address)
			{
				T value;
				std::memcpy(&value, reinterpret_cast<const void*>(a_address), sizeof(T));
				return value;
			}

			/** @brief The pointer that a call or a jump through [rip + d] at a_code reads, else 0. */
			std::uintptr_t SlotOf(std::uintptr_t a_code, std::uint8_t a_mode)
			{
				if (Load<std::uint8_t>(a_code) != 0xFF || Load<std::uint8_t>(a_code + 1) != a_mode)
					return 0;
				const auto slot = a_code + 6 + Load<std::int32_t>(a_code + 2);
				return Readable(slot, sizeof(std::uintptr_t)) ? slot : 0;
			}

			/**
			 * @brief The pointer the code at a_code calls through when it leads into a_module, else 0. That is a stub: the instruction the patch
			 * replaced, a call through a pointer beside the stub, and a jump back. Jumps on the way to it are followed.
			 */
			std::uintptr_t SlotInto(std::uintptr_t a_code, HMODULE a_module)
			{
				constexpr int kMostJumps = 4;
				constexpr std::size_t kMostMoved = 16;  // bytes of replaced instructions before the call
				for (int i = 0; i < kMostJumps && Readable(a_code, kMostMoved + 6); ++i) {
					if (const auto slot = SlotOf(a_code, 0x25))
						a_code = Load<std::uintptr_t>(slot);
					else if (Load<std::uint8_t>(a_code) == 0xE9)
						a_code += 5 + Load<std::int32_t>(a_code + 1);
					else {
						for (std::size_t skip = 0; skip <= kMostMoved; ++skip)
							if (const auto call = SlotOf(a_code + skip, 0x15); call && Util::ModuleAt(Load<std::uintptr_t>(call)) == a_module)
								return call;
						return 0;
					}
				}
				return 0;
			}

			/** @brief The pointer Renderer::End's patched Present call goes through, 0 when Display Tweaks patched nothing or in another way. */
			std::uintptr_t FindSlot(HMODULE a_module)
			{
				const auto end = REL::RelocationID(75461, 77246).address();
				DWORD64 base = 0;
				const auto* function = ::RtlLookupFunctionEntry(end, &base, nullptr);
				if (!function)
					return 0;
				// The compiler splits a function's unwind data where the prologue is shrink-wrapped: the later parts are chained to the first.
				auto last = base + function->EndAddress;
				while (const auto* part = ::RtlLookupFunctionEntry(last, &base, nullptr)) {
					constexpr std::uint8_t kChained = UNW_FLAG_CHAININFO << 3;
					if (base + part->BeginAddress != last || !(Load<std::uint8_t>(base + part->UnwindData) & kChained))
						break;
					last = base + part->EndAddress;
				}
				const auto game = Util::ModuleAt(end);
				for (auto at = end; at + 6 <= last; ++at) {
					const auto op = Load<std::uint8_t>(at);
					const auto mode = Load<std::uint8_t>(at + 1);
					const bool relative = op == 0xE8 || op == 0xE9;
					if (!relative && (op != 0xFF || (mode != 0x15 && mode != 0x25)))
						continue;
					const auto code = relative ? at + 5 + Load<std::int32_t>(at + 1) : at;
					if (relative && Util::ModuleAt(code) == game)
						continue;
					if (const auto slot = SlotInto(code, a_module))
						return slot;
				}
				return 0;
			}

			/** @brief A key's value, from its INI file or the _custom one over it. */
			std::wstring Setting(const wchar_t* a_section, const std::wstring& a_key)
			{
				std::wstring found;
				for (const auto* name : { L"SSEDisplayTweaks.ini", L"SSEDisplayTweaks_custom.ini" }) {
					const auto file = std::filesystem::current_path() / "Data" / "SKSE" / "Plugins" / name;
					wchar_t value[16]{};
					::GetPrivateProfileStringW(a_section, a_key.c_str(), L"", value, static_cast<DWORD>(std::size(value)), file.c_str());
					if (value[0])
						found = value;
				}
				return found;
			}

			/** @brief What else its function does for the render thread's presents, empty for nothing: then the present may go past it. */
			std::string_view OtherWork()
			{
				if (const auto display = Setting(L"OSD", L"Enable"); !_wcsicmp(display.c_str(), L"true") || display == L"1")
					return "its on-screen display is on";
				// Limits of their own for single menus, some of which the render thread draws.
				for (const auto* menu : { L"", L"Map", L"Inventory", L"Journal", L"Custom", L"Main", L"Race", L"Perk", L"Book", L"Lockpick", L"Console", L"Tween", L"SleepWait" })
					if (std::wcstod(Setting(L"Render", std::wstring(L"UIFramerateLimit") + menu).c_str(), nullptr) > 0.0)
						return "it has a limit for menus";
				return {};
			}

			void TakeOver()
			{
				if (!Compat::IsLoaded(Compat::Mod::DisplayTweaks))
					return;
				const auto module = ::GetModuleHandleW(L"SSEDisplayTweaks.dll");
				if (!module)
					return;
				if (const auto other = OtherWork(); !other.empty()) {
					logger::info("[Pacing] SSE Display Tweaks' limiter stays where it is: {}", other);
					return;
				}
				const auto slot = FindSlot(module);
				DWORD old = 0;
				if (!slot || !::VirtualProtect(reinterpret_cast<void*>(slot), sizeof(std::uintptr_t), PAGE_EXECUTE_READWRITE, &old)) {
					logger::warn("[Pacing] SSE Display Tweaks' present was not found in Renderer::End, so its limiter stays where it is");
					return;
				}
				g_original.store(reinterpret_cast<PresentFn>(Load<std::uintptr_t>(slot)), std::memory_order_release);
				// Only the thread that owns rendering calls Renderer::End, and that is this one now.
				::_InterlockedExchange64(reinterpret_cast<volatile long long*>(slot), reinterpret_cast<long long>(&Present));
				::VirtualProtect(reinterpret_cast<void*>(slot), sizeof(std::uintptr_t), old, &old);
				logger::info("[Pacing] SSE Display Tweaks' limit is held before each frame from here on; its own wait stays in menus and loading screens");
			}
		}

		void SleepUntil(Clock::time_point a_until, Clock::time_point a_now)
		{
			ZoneScopedN("CS.Native.FrameLimiter");
			const double sleepMs = std::chrono::duration<double, std::milli>(a_until - a_now).count();
			// Queued driver frees run first. The wake time does not move with them.
			if (FreeSlice::On()) {
				FreeSlice::Begin(FreeSlice::Window::Limiter, sleepMs);
				FreeSlice::Run();
				FreeSlice::End();
			}
			Util::SleepUntil(a_until);
			FrameTiming::AddWaitMs(sleepMs);
			PresentTrace::Current().limiterSleepMs = static_cast<float>(sleepMs);
		}

		void LogPacer(PresentTrace::Pacer a_pacer, double a_fps)
		{
			static std::optional<std::pair<PresentTrace::Pacer, double>> s_logged;
			const std::pair now{ a_pacer, a_pacer == PresentTrace::Pacer::Limiter ? a_fps : 0.0 };
			if (std::exchange(s_logged, now) == now)
				return;
			switch (a_pacer) {
			case PresentTrace::Pacer::Reflex:
				logger::info("[Pacing] Reflex paces the frames, and holds every limit; CS's limiter is idle");
				break;
			case PresentTrace::Pacer::Limiter:
				logger::info("[Pacing] CS's limiter paces the frames: {}, at most one frame waits for the GPU", a_fps > 0.0 ? fmt::format("{:.2f} fps", a_fps) : std::string("no cap"));
				break;
			default:
				logger::info("[Pacing] CS's limiter is off (CS_FRAME_LIMITER)");
				break;
			}
		}
	}

	bool On()
	{
		static const bool s_on = !Switches::Off("CS_FRAME_LIMITER");
		return s_on;
	}

	bool ReflexPaces()
	{
		if (!Streamline::GetSingleton()->ReflexSleepsRender())
			return false;
		// With its low-latency mode off, Reflex still limits the frames that other threads present. After those it would hold one more here.
		return !On() || globals::features::upscaling.PublishedPacing().reflex;
	}

	void SetLimit(double a_fps)
	{
		g_limit.store(a_fps, std::memory_order_release);
	}

	void Pace(bool a_reflex)
	{
		using PresentTrace::Pacer;
		if (On()) {
			static std::once_flag s_once;
			std::call_once(s_once, &DisplayTweaks::TakeOver);
		}
		const double fps = g_limit.load(std::memory_order_acquire);
		auto& pacer = PresentTrace::Current().pacer;
		pacer = a_reflex ? Pacer::Reflex : On() ? Pacer::Limiter :
		                                          Pacer::None;
		LogPacer(pacer, fps);
		if (pacer != Pacer::Limiter)
			return;
		const auto now = Clock::now();
		const auto next = g_last + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(fps > 0.0 ? 1.0 / fps : 0.0));
		// A late frame starts the interval again: a shorter one after it, to catch up, would be a second uneven frame.
		g_holdsRate = now < next;
		if (!g_holdsRate) {
			g_last = now;
			return;
		}
		SleepUntil(next, now);
		// From the wake time asked for, so a late wake-up does not lengthen the average interval.
		g_last = next;
	}

	void NoteStart()
	{
		const auto now = Clock::now();
		const double fps = g_limit.load(std::memory_order_acquire);
		// Reflex's sleep ends within a few percent of the interval it was asked for.
		constexpr double kReflexSlack = 1.05;
		g_holdsRate = fps > 0.0 && std::chrono::duration<double>(now - g_last).count() <= kReflexSlack / fps;
		g_last = now;
	}

	bool HoldsRate()
	{
		return g_holdsRate;
	}

	bool FollowsGpu()
	{
		// Frame generation's layer shows frames at its own pace and needs the frames the engine's latency lets it have.
		return On() && RenderThread::OnRenderThread() && !ReflexPaces() && !globals::features::upscaling.IsFrameGenerationActive();
	}

	bool TookOver()
	{
		return DisplayTweaks::g_original.load(std::memory_order_acquire) != nullptr;
	}

	void NotePresentArguments(UINT a_syncInterval, UINT a_flags)
	{
		if (DisplayTweaks::t_inOriginal)
			DisplayTweaks::g_arguments.store((std::uint64_t(a_syncInterval) << 32) | a_flags, std::memory_order_release);
	}
}
