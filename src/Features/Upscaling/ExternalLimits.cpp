#include "Features/Upscaling/ExternalLimits.h"
#include "Compat/Compat.h"

#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "Globals.h"
#include "RenderGraph/Native/FrameLimiter.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Clocks.h"
#include "Utils/Switches.h"

#include <charconv>
#include <filesystem>

namespace ExternalLimits
{
	namespace
	{
		// Renderer::End's wait: 16.3934 ms from the moment the last Present returned to the next Present call (SE 75461 / AE 77246).
		constexpr double kEngineLockMs = 16.3934;
		constexpr double kEngineLockFps = 1000.0 / kEngineLockMs;

		// CS holds the engine lock's interval at the present (WaitAtPresent): bLockFramerate was on and Reflex cannot pace.
		std::atomic<bool> g_csHoldsLock{ false };
		// Display Tweaks' limit, which it holds itself before the frames that other threads than native's render thread present. 0 for none.
		std::atomic<double> g_displayTweaksLimit{ 0.0 };

		/** @brief [Render] FramerateLimit in a_file, or a_fallback when the file or the key is missing or not a number. */
		double DisplayTweaksLimitIn(const std::filesystem::path& a_file, double a_fallback)
		{
			std::error_code error;
			if (!std::filesystem::exists(a_file, error))
				return a_fallback;
			wchar_t wide[32]{};
			::GetPrivateProfileStringW(L"Render", L"FramerateLimit", L"", wide, static_cast<DWORD>(std::size(wide)), a_file.c_str());
			char text[32]{};
			std::size_t n = 0;
			for (; wide[n] && n + 1 < std::size(text); ++n)
				text[n] = static_cast<char>(wide[n]);
			double value = 0.0;
			const auto [end, ec] = std::from_chars(text, text + n, value);
			return ec == std::errc{} && end != text ? value : a_fallback;
		}

		/**
		* @brief SSE Display Tweaks' game frame-rate limit, 0 for none, as it reads it: its INI file, then the _custom one over it. It limits
		* only with a positive value.
		*/
		double DisplayTweaksLimit()
		{
			const std::filesystem::path folder = std::filesystem::current_path() / "Data" / "SKSE" / "Plugins";
			double limit = DisplayTweaksLimitIn(folder / "SSEDisplayTweaks.ini", 0.0);
			limit = DisplayTweaksLimitIn(folder / "SSEDisplayTweaks_custom.ini", limit);
			return limit > 0.0 ? limit : 0.0;
		}

		struct Limits
		{
			double rendered = 0.0;
			bool displayTweaks = false;   // the limit is Display Tweaks' own
			RE::Setting* lock = nullptr;  // bLockFramerate, while CS still has to turn it off
		};

		Limits Read()
		{
			Limits limits;
			if (Compat::IsLoaded(Compat::Mod::DisplayTweaks)) {
				// Display Tweaks turns bLockFramerate off itself and limits in its Present replacement.
				limits.rendered = DisplayTweaksLimit();
				limits.displayTweaks = true;
				g_displayTweaksLimit.store(limits.rendered, std::memory_order_release);
				logger::info("[Pacing] SSE Display Tweaks' FramerateLimit: {:.1f} fps", limits.rendered);
			} else if (auto* lock = CS_ENGINE_READ(Ini, RE::GetINISetting("bLockFramerate:Display")); lock && lock->GetBool()) {
				limits.rendered = kEngineLockFps;
				limits.lock = lock;
				logger::info("[Pacing] bLockFramerate is on: {:.1f} fps", limits.rendered);
			}
			return limits;
		}
	}

	double RenderedFrameRateLimit()
	{
		static Limits s_limits = Read();
		// Either way the engine's busy-wait goes: with Reflex it would only sit between the record and the Present, without it it
		// leaves the Present hook's work out of its interval.
		if (s_limits.lock) {
			s_limits.lock->data.b = false;
			s_limits.lock = nullptr;
			if (Streamline::GetSingleton()->IsReflexSupported())
				logger::info("[Pacing] bLockFramerate turned off: Reflex holds its {:.1f} fps", s_limits.rendered);
			else {
				g_csHoldsLock.store(true, std::memory_order_release);
				logger::info("[Pacing] bLockFramerate turned off: CS holds its {:.1f} fps at the present", s_limits.rendered);
			}
		}
		// Reflex reported later: it holds the limit from here on.
		if (g_csHoldsLock.load(std::memory_order_relaxed) && Streamline::GetSingleton()->IsReflexSupported()) {
			g_csHoldsLock.store(false, std::memory_order_release);
			logger::info("[Pacing] Reflex holds the engine lock's {:.1f} fps from here on", s_limits.rendered);
		}
		// Unless CS's limiter took it over, Display Tweaks goes on waiting inside the render thread's Renderer::End. A second limiter at the
		// same rate would drift against it.
		if (s_limits.displayTweaks && RenderGraph::Engine::Native::RenderThread::Running() && !RenderGraph::Engine::Native::FrameLimiter::TookOver())
			return 0.0;
		return s_limits.rendered;
	}

	std::chrono::steady_clock::duration WaitAtPresent()
	{
		using clock = std::chrono::steady_clock;
		static clock::time_point s_last{};
		namespace Native = RenderGraph::Engine::Native;
		double fps = 0.0;
		if (!Native::FrameLimiter::On() || !Native::RenderThread::OnRenderThread()) {
			if (g_csHoldsLock.load(std::memory_order_acquire))
				fps = kEngineLockFps;
			// Reflex, where the card has it, holds CS's own limits at the input poll of these frames.
			if (Native::FrameLimiter::On() && !Streamline::GetSingleton()->IsReflexSupported()) {
				const double own = globals::features::upscaling.PublishedPacing().renderedLimit;
				// Two limiters at about the same rate drift against each other, so the tighter one waits alone.
				const double tweaks = g_displayTweaksLimit.load(std::memory_order_acquire);
				if (tweaks <= 0.0 || own < tweaks)
					fps = Tighter(fps, own);
			}
		}
		if (fps <= 0.0) {
			s_last = {};
			return {};
		}
		const auto start = clock::now();
		const auto next = s_last + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / fps));
		if (s_last == clock::time_point{} || start >= next) {
			s_last = start;
			return {};
		}
		ZoneScopedN("CS.Present.FrameLimit");
		Util::SleepUntil(next);
		// The next interval starts at this one's deadline, so a late wake-up does not lengthen the average period.
		s_last = next;
		return clock::now() - start;
	}

	double Tighter(double a_limit, double a_other)
	{
		if (a_limit <= 0.0)
			return (std::max)(a_other, 0.0);
		if (a_other <= 0.0)
			return a_limit;
		return (std::min)(a_limit, a_other);
	}
}
