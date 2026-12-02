#include "Features/Upscaling/ExternalLimits.h"
#include "Compat/Compat.h"

#include "Features/Upscaling/Streamline.h"
#include "RenderGraph/Switches.h"
#include "Snapshot/EngineReads.h"

#include <charconv>
#include <filesystem>

namespace ExternalLimits
{
	namespace
	{
		// Renderer::End's wait: 16.3934 ms since the last Present returned (SE 75461 / AE 77246, time-pacing.md).
		constexpr double kEngineLockFps = 1000.0 / 16.3934;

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
		* @brief SSE Display Tweaks' game frame-rate limit, 0 for none, as it reads it: Data\SKSE\Plugins\SSEDisplayTweaks.ini, then
		* SSEDisplayTweaks_custom.ini over it. Display Tweaks limits only with a positive value.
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
			RE::Setting* lock = nullptr;  // bLockFramerate, while CS still has to turn it off
		};

		Limits Read()
		{
			Limits limits;
			if (Compat::IsLoaded(Compat::Mod::DisplayTweaks)) {
				// Display Tweaks turns bLockFramerate off itself and limits in its Present replacement.
				limits.rendered = DisplayTweaksLimit();
				logger::info("[Pacing] SSE Display Tweaks' FramerateLimit: {:.1f} fps; Reflex takes it as a limit where it paces", limits.rendered);
			} else if (auto* lock = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("bLockFramerate:Display")); lock && lock->GetBool()) {
				limits.rendered = kEngineLockFps;
				limits.lock = lock;
				logger::info("[Pacing] bLockFramerate is on: {:.1f} fps; Reflex takes it as a limit where it paces", limits.rendered);
			}
			return limits;
		}
	}

	double RenderedFrameRateLimit()
	{
		static const bool s_on = Switches::Value("CS_PACING_EXTERNAL_LIMIT") != "0";
		if (!s_on)
			return 0.0;
		static Limits s_limits = Read();
		// Reflex paces from its first frame on: Renderer::End's busy-wait would only sit between the record and the Present.
		if (s_limits.lock) {
			auto* streamline = Streamline::GetSingleton();
			if (streamline->IsReflexSupported()) {
				s_limits.lock->data.b = false;
				s_limits.lock = nullptr;
				logger::info("[Pacing] bLockFramerate turned off: Reflex holds its {:.1f} fps", s_limits.rendered);
			}
		}
		return s_limits.rendered;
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
