// The test command "presenthook": a plugin's hooks on the swap chain's Present. See PresentHooks.h.
#include "Testing/PresentHooks.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Globals.h"
#	include "RenderGraph/Native/Native.h"
#	include "RenderGraph/Native/PluginPresents.h"

#	include <array>
#	include <charconv>
#	include <chrono>

namespace Testing::PresentHooks
{
	namespace
	{
		namespace PluginPresents = RenderGraph::Engine::Native::PluginPresents;
		using Clock = std::chrono::steady_clock;

		// The lab helper's exports (tools/cs-test/lab/plugin/src/PresentHook.h).
		struct HookCounts
		{
			std::uint64_t calls = 0, wrong = 0;
			std::uint32_t wrongThread = 0;
			std::int32_t result = 0;
		};
		struct Helper
		{
			bool (*hook)(void*) = nullptr;
			void (*sleep)(std::uint32_t) = nullptr;
			void (*reset)(std::uint32_t) = nullptr;
			void (*read)(std::uint32_t, HookCounts*) = nullptr;

			bool Found() const { return hook && sleep && reset && read; }
		};
		const Helper& Lab()
		{
			static const Helper s_helper = [] {
				Helper helper;
				if (const auto module = ::GetModuleHandleW(L"!CSTestLab.dll")) {
					const auto find = [&](auto& a_out, const char* a_name) { a_out = reinterpret_cast<std::remove_reference_t<decltype(a_out)>>(::GetProcAddress(module, a_name)); };
					find(helper.hook, "CSTestLab_HookPresent");
					find(helper.sleep, "CSTestLab_SleepInPresent");
					find(helper.reset, "CSTestLab_ResetPresents");
					find(helper.read, "CSTestLab_ReadPresents");
				}
				return helper;
			}();
			return s_helper;
		}

		// Calls at a stretch's ends that the counts it is compared with do not hold, or the other way round.
		constexpr std::uint64_t kEnds = 2;
		// A stretch with a sleeping hook must present at least this share of the reference's rate.
		constexpr double kSameRate = 0.85;

		struct State
		{
			bool set = false, started = false;
			std::uint32_t sleep = 0;
			std::uint64_t updates = 0;  // in this stretch
			PluginPresents::Counts start;
			Clock::time_point from;
			double reference = 0.0;  // the real presents a second without a sleep
		} g_state;

		bool Near(std::uint64_t a_count, std::uint64_t a_expected)
		{
			return a_count + kEnds >= a_expected && a_expected + kEnds >= a_count;
		}

		bool Check(std::string& a_error)
		{
			auto& s = g_state;
			const double seconds = std::chrono::duration<double>(Clock::now() - s.from).count();
			const auto now = PluginPresents::Totals();
			const auto presents = now.presents - s.start.presents, renders = now.renders - s.start.renders;
			const auto several = now.several - s.start.several, answered = now.answered - s.start.answered, offThread = now.offThread - s.start.offThread;
			const double rate = static_cast<double>(presents) / seconds;
			const bool moved = PluginPresents::On();
			std::array<HookCounts, 2> hooks;
			for (std::uint32_t i = 0; i < hooks.size(); ++i)
				Lab().read(i, &hooks[i]);
			logger::info(
				"[TEST] presenthook: {:.1f} s, a sleep of {} ms: {} game updates, {} renders, {} real presents ({:.1f} a second); the vtable's hook {} calls ({} off the main "
				"thread), the patch {} calls ({} off the main thread), {} answered; plugins' chain {:.2f} ms an update",
				seconds, s.sleep, s.updates, renders, presents, rate, hooks[0].calls, hooks[0].wrong, hooks[1].calls, hooks[1].wrong, answered,
				s.updates ? static_cast<double>(now.hookUs - s.start.hookUs) / 1000.0 / static_cast<double>(s.updates) : 0.0);
			const auto fail = [&](std::string a_why) {
				logger::error("[TEST] presenthook: FAIL {}", a_why);
				a_error = "presenthook: " + std::move(a_why);
				return false;
			};
			if (s.updates < 30 || presents < 30)
				return fail(fmt::format("the stretch is too short: {} updates, {} presents", s.updates, presents));
			if (several)
				return fail(fmt::format("{} renders presented more than once", several));
			if (!Near(presents, renders))
				return fail(fmt::format("{} real presents for {} renders", presents, renders));
			for (std::size_t i = 0; i < hooks.size(); ++i) {
				const auto& hook = hooks[i];
				const char* const name = i ? "the patch" : "the vtable's hook";
				if (FAILED(hook.result))
					return fail(fmt::format("{} got {:#x} from its original", name, static_cast<std::uint32_t>(hook.result)));
				if (moved && hook.wrong)
					return fail(fmt::format("{} ran {} times off the main thread, last on {}", name, hook.wrong, hook.wrongThread));
				if (moved && !Near(hook.calls, s.updates))
					return fail(fmt::format("{} ran {} times in {} game updates", name, hook.calls, s.updates));
				if (!moved && hook.wrong != hook.calls)
					return fail(fmt::format("with the switch at 0, {} ran {} times on the main thread", name, hook.calls - hook.wrong));
				if (!moved && !Near(hook.calls, presents))
					return fail(fmt::format("with the switch at 0, {} ran {} times for {} real presents", name, hook.calls, presents));
			}
			if (moved && (offThread || !Near(answered, s.updates)))
				return fail(fmt::format("{} hooks entered on the render thread, {} calls answered in {} game updates", offThread, answered, s.updates));
			if (!s.sleep)
				s.reference = rate;
			else if (moved && s.reference <= 0.0)
				return fail("no stretch without a sleep came first");
			else if (moved && rate < kSameRate * s.reference)
				return fail(fmt::format("{:.1f} real presents a second with a hook that sleeps {} ms, {:.1f} without", rate, s.sleep, s.reference));
			return true;
		}
	}

	bool Command(const std::string& a_arg, std::string& a_error)
	{
		auto& s = g_state;
		const auto& lab = Lab();
		if (!RenderGraph::Engine::Native::Active() || !globals::d3d::swapChain) {
			a_error = "presenthook needs a native mode";
			return false;
		}
		if (!lab.Found()) {
			a_error = "presenthook: !CSTestLab.dll is not loaded or has no Present hook; build tools/cs-test/lab/plugin";
			return false;
		}
		if (a_arg == "set") {
			s.set = lab.hook(globals::d3d::swapChain);
			if (!s.set)
				a_error = "presenthook: the hooks could not be set";
			return s.set;
		}
		if (!s.set) {
			a_error = "presenthook: \"set\" comes first";
			return false;
		}
		if (a_arg == "start") {
			s.updates = 0;
			s.start = PluginPresents::Totals();
			s.from = Clock::now();
			s.started = true;
			lab.reset(::GetCurrentThreadId());
			return true;
		}
		if (a_arg == "check") {
			if (std::exchange(s.started, false))
				return Check(a_error);
			a_error = "presenthook: \"start\" comes before \"check\"";
			return false;
		}
		constexpr std::string_view kSleep = "sleep=";
		if (a_arg.starts_with(kSleep)) {
			std::uint32_t sleep = 0;
			const auto* const end = a_arg.data() + a_arg.size();
			if (const auto parsed = std::from_chars(a_arg.data() + kSleep.size(), end, sleep); parsed.ec == std::errc{} && parsed.ptr == end && sleep <= 1000) {
				s.sleep = sleep;
				lab.sleep(sleep);
				return true;
			}
		}
		a_error = fmt::format("'{}' is not set, sleep=<0 to 1000>, start or check", a_arg);
		return false;
	}

	void OnGameUpdate()
	{
		if (g_state.started)
			++g_state.updates;
	}
}

#else

namespace Testing::PresentHooks
{
	bool Command(const std::string&, std::string&) { return true; }
	void OnGameUpdate() {}
}

#endif
