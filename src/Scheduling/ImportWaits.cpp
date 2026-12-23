// The replaced imports: the functions that time the calls, the choice of modules, the swap and the way back. See ImportWaits.h.

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <Psapi.h>
#include <intrin.h>

#include "Scheduling/EngineTrace.h"
#include "Scheduling/ImportSwap.h"
#include "Scheduling/ImportWaits.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwctype>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Scheduling::ImportWaits
{
	namespace
	{
		using EngineTrace::Call;
		constexpr auto kCalls = static_cast<std::size_t>(Call::kCount);

		// The system's functions, set before the first swap and never changed after it.
		std::array<void*, kCalls> g_real{};

		/** @brief Times one call. Without a recording, or on a thread that is not recorded, it only passes the call on. */
		template <Call C, class F>
		struct Timed;
		template <Call C, class R, class... A>
		struct Timed<C, R(A...)>
		{
			static R thunk(A... a_arguments)
			{
				const auto real = reinterpret_cast<R (*)(A...)>(g_real[static_cast<std::size_t>(C)]);
				if (!EngineTrace::Waits())
					return real(a_arguments...);
				const auto start = EngineTrace::WaitBegins();
				if constexpr (std::is_void_v<R>) {
					real(a_arguments...);
					EngineTrace::WaitEnds(C, start, _ReturnAddress());
				} else {
					const auto result = real(a_arguments...);
					EngineTrace::WaitEnds(C, start, _ReturnAddress());
					return result;
				}
			}
		};

		/**
		* @brief A lock's acquire. It is tried first, as the system's function does too: a free lock costs no clock read, and only a held one
		* counts as a wait.
		*/
		template <Call C, class L, auto Try>
		struct TimedLock
		{
			static void thunk(L* a_lock)
			{
				const auto real = reinterpret_cast<void (*)(L*)>(g_real[static_cast<std::size_t>(C)]);
				if (!EngineTrace::Waits()) {
					real(a_lock);
					return;
				}
				if (Try(a_lock))
					return;
				const auto start = EngineTrace::WaitBegins();
				real(a_lock);
				EngineTrace::WaitEnds(C, start, _ReturnAddress());
			}
		};
		bool TrySection(CRITICAL_SECTION* a_lock) { return ::TryEnterCriticalSection(a_lock) != FALSE; }
		bool TryExclusive(SRWLOCK* a_lock) { return ::TryAcquireSRWLockExclusive(a_lock) != 0; }
		bool TryShared(SRWLOCK* a_lock) { return ::TryAcquireSRWLockShared(a_lock) != 0; }

		std::array<ImportSwap::Function, kCalls> MakeFunctions()
		{
			std::array<ImportSwap::Function, kCalls> out;
			const auto set = [&](Call a_call, const char* a_name, auto* a_thunk) {
				auto& function = out[static_cast<std::size_t>(a_call)];
				function.name = a_name;
				std::size_t found = 0;
				// kernel32's comes first and is the one called: it leads to kernelbase's, and so through a detour in either.
				for (const auto* library : { L"kernel32.dll", L"kernelbase.dll", L"user32.dll" }) {
					const auto module = ::GetModuleHandleW(library);
					auto* address = module ? reinterpret_cast<void*>(::GetProcAddress(module, a_name)) : nullptr;
					if (address && found < std::size(function.from) && (!found || function.from[0] != address))
						function.from[found++] = address;
				}
				// A missing one matches nothing: imports are never null.
				g_real[static_cast<std::size_t>(a_call)] = function.from[0];
				if (found)
					function.to = reinterpret_cast<void*>(a_thunk);
				else
					function.name = "";
			};
#define CS_TIMED(a_name) set(Call::a_name, #a_name, &Timed<Call::a_name, decltype(::a_name)>::thunk)
			CS_TIMED(WaitForSingleObject);
			CS_TIMED(WaitForSingleObjectEx);
			CS_TIMED(WaitForMultipleObjects);
			CS_TIMED(WaitForMultipleObjectsEx);
			CS_TIMED(SignalObjectAndWait);
			CS_TIMED(MsgWaitForMultipleObjects);
			CS_TIMED(MsgWaitForMultipleObjectsEx);
			CS_TIMED(WaitMessage);
			CS_TIMED(Sleep);
			CS_TIMED(SleepEx);
			CS_TIMED(SwitchToThread);
			CS_TIMED(SleepConditionVariableCS);
			CS_TIMED(SleepConditionVariableSRW);
			CS_TIMED(WaitOnAddress);
			CS_TIMED(ReadFile);
			CS_TIMED(WriteFile);
			CS_TIMED(FlushFileBuffers);
#undef CS_TIMED
			set(Call::EnterCriticalSection, "EnterCriticalSection", &TimedLock<Call::EnterCriticalSection, CRITICAL_SECTION, &TrySection>::thunk);
			set(Call::AcquireSRWLockExclusive, "AcquireSRWLockExclusive", &TimedLock<Call::AcquireSRWLockExclusive, SRWLOCK, &TryExclusive>::thunk);
			set(Call::AcquireSRWLockShared, "AcquireSRWLockShared", &TimedLock<Call::AcquireSRWLockShared, SRWLOCK, &TryShared>::thunk);
			return out;
		}

		const std::array<ImportSwap::Function, kCalls>& Functions()
		{
			static const auto functions = MakeFunctions();
			return functions;
		}

		struct State
		{
			std::mutex mutex;  // workers only
			std::vector<ImportSwap::Slot> slots;
			std::vector<HMODULE> held;  // the swapped modules, which must not unload meanwhile
			Report report;
		};
		State& Get()
		{
			static State state;
			return state;
		}
		std::atomic<bool> g_in{ false };

		std::wstring Lower(std::wstring a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](wchar_t a_char) { return static_cast<wchar_t>(std::towlower(a_char)); });
			return a_text;
		}

		std::wstring PathOf(HMODULE a_module)
		{
			std::wstring path(1024, L'\0');
			path.resize(::GetModuleFileNameW(a_module, path.data(), static_cast<DWORD>(path.size())));
			return Lower(std::move(path));
		}

		std::wstring_view FileOf(std::wstring_view a_path)
		{
			const auto cut = a_path.find_last_of(L"\\/");
			return cut == std::wstring_view::npos ? a_path : a_path.substr(cut + 1);
		}

		std::string Narrow(std::wstring_view a_text)
		{
			std::string out(a_text.size() * 3, '\0');
			out.resize(static_cast<std::size_t>(std::max(0, ::WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr))));
			return out;
		}

		/** @brief Whether the module at a_path calls for the game or a plugin. Of Windows' folder only the C++ runtime does. */
		bool Wanted(const std::wstring& a_path)
		{
			static const auto windows = [] {
				std::wstring path(MAX_PATH, L'\0');
				path.resize(::GetSystemWindowsDirectoryW(path.data(), MAX_PATH));
				return Lower(std::move(path)) + L'\\';
			}();
			if (a_path.empty())
				return false;
			if (!a_path.starts_with(windows))
				return true;
			const auto file = FileOf(a_path);
			return file.starts_with(L"msvcp140") || file.starts_with(L"vcruntime140") || file.starts_with(L"concrt140") || file == L"ucrtbase.dll";
		}

		std::string HolderOf(const void* a_address)
		{
			HMODULE module = nullptr;
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module))
				return "code in no module";
			const auto path = PathOf(module);
			return Narrow(FileOf(path));
		}

		double MsSince(std::int64_t a_start)
		{
			LARGE_INTEGER frequency;
			::QueryPerformanceFrequency(&frequency);
			return 1000.0 * static_cast<double>(EngineTrace::Now() - a_start) / static_cast<double>(frequency.QuadPart);
		}
	}

	void Swap(bool (*a_go)())
	{
		auto& state = Get();
		const std::scoped_lock lock(state.mutex);
		if (g_in.load(std::memory_order_acquire))
			return;
		const auto start = EngineTrace::Now();
		// What another hook kept from a recording before stays in the list: it still calls through our function.
		state.report = {};
		const auto& functions = Functions();
		std::vector<HMODULE> modules(2048);
		DWORD bytes = 0;
		if (!::EnumProcessModules(::GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes))
			bytes = 0;
		modules.resize(std::min<std::size_t>(modules.size(), bytes / sizeof(HMODULE)));
		g_in.store(true, std::memory_order_release);
		for (const auto listed : modules) {
			if (!a_go())
				break;
			// A reference of our own, so that the tables stay until Restore. It fails for a module that is gone by now.
			HMODULE module = nullptr;
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(listed), &module))
				continue;
			std::vector<ImportSwap::Found> found;
			const auto path = PathOf(module);
			const auto before = state.slots.size();
			if (Wanted(path)) {
				if (!ImportSwap::Find(reinterpret_cast<std::uintptr_t>(module), functions, found))
					++state.report.failed;
				state.report.failed += static_cast<std::uint32_t>(ImportSwap::Swap(found, functions, state.slots));
				for (const auto& item : found)
					if (item.foreign && item.value != functions[item.function].to && state.report.foreign.size() < 64)
						state.report.foreign.push_back(Narrow(FileOf(path)) + ": " + functions[item.function].name + ", held by " + HolderOf(item.value));
			}
			if (state.slots.size() == before) {
				::FreeLibrary(module);
				continue;
			}
			state.held.push_back(module);
			++state.report.modules;
		}
		state.report.imports = static_cast<std::uint32_t>(state.slots.size());
		state.report.swapMs = MsSince(start);
	}

	void Restore()
	{
		auto& state = Get();
		const std::scoped_lock lock(state.mutex);
		if (!g_in.load(std::memory_order_acquire))
			return;
		const auto start = EngineTrace::Now();
		state.report.left = static_cast<std::uint32_t>(ImportSwap::Restore(std::exchange(state.slots, {})).size());
		for (const auto module : std::exchange(state.held, {}))
			::FreeLibrary(module);
		state.report.restoreMs = MsSince(start);
		g_in.store(false, std::memory_order_release);
	}

	bool In() noexcept { return g_in.load(std::memory_order_acquire); }

	Report LastReport()
	{
		auto& state = Get();
		const std::scoped_lock lock(state.mutex);
		return state.report;
	}
}
