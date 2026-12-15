#include "PageHeapReads.h"

#include "Utils/Switches.h"

#include <array>
#include <cstring>
#include <mutex>

namespace Testing
{
	namespace
	{
		constexpr std::size_t kMaxLogged = 128;
		constexpr ULONG kMaxFrames = 24;
		constexpr std::size_t kCallersShown = 6;

		HMODULE ModuleOf(const void* a_address)
		{
			HMODULE module = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module);
			return module;
		}

		std::string ModuleName(HMODULE a_module)
		{
			char path[MAX_PATH]{};
			if (!a_module || !GetModuleFileNameA(a_module, path, MAX_PATH))
				return "?";
			const char* slash = std::strrchr(path, '\\');
			return slash ? slash + 1 : path;
		}

		/** @brief A module that reads memory on its caller's behalf. */
		bool ReadsForItsCaller(HMODULE a_module)
		{
			static constexpr const wchar_t* kNames[] = { L"ntdll.dll", L"KernelBase.dll", L"kernel32.dll", L"verifier.dll", L"ucrtbase.dll", L"vcruntime140.dll",
				L"vcruntime140_1.dll", L"msvcp140.dll", L"msvcrt.dll" };
			return std::ranges::any_of(kNames, [&](const wchar_t* name) { return GetModuleHandleW(name) == a_module; });
		}

		std::string Name(const void* a_address)
		{
			const auto module = ModuleOf(a_address);
			return fmt::format("{}+{:#x}", ModuleName(module), reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(module));
		}

		/** @brief Opens a closed heap page for reading. False when the address is not one, so the fault is an ordinary crash. */
		bool OpenForReading(void* a_address)
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(a_address, &info, sizeof(info)) || info.State == MEM_FREE || info.Type != MEM_PRIVATE)
				return false;  // a null or wild pointer, or a mapped file
			if (info.State == MEM_RESERVE)
				return VirtualAlloc(a_address, 1, MEM_COMMIT, PAGE_READONLY) != nullptr;
			if (info.Protect != PAGE_NOACCESS)
				// Another thread opened it, or the heap reused it, since the fault.
				return (info.Protect & PAGE_GUARD) == 0;
			DWORD old = 0;
			return VirtualProtect(a_address, 1, PAGE_READONLY, &old) != FALSE;
		}

		LONG CALLBACK OnBadRead(EXCEPTION_POINTERS* a_exception)
		{
			const auto& record = *a_exception->ExceptionRecord;
			if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2 || record.ExceptionInformation[0] != 0)
				return EXCEPTION_CONTINUE_SEARCH;

			void* frames[kMaxFrames]{};
			const auto count = CaptureStackBackTrace(0, kMaxFrames, frames, nullptr);
			// The frames before the faulting instruction are this handler and Windows' exception dispatch.
			std::size_t first = 0;
			while (first < count && frames[first] != record.ExceptionAddress)
				++first;

			auto reader = ModuleOf(record.ExceptionAddress);
			for (std::size_t i = first + 1; i < count && ReadsForItsCaller(reader); ++i)
				reader = ModuleOf(frames[i]);
			static const auto self = ModuleOf(reinterpret_cast<const void*>(&OnBadRead));
			if (reader == self)
				return EXCEPTION_CONTINUE_SEARCH;

			auto* const address = reinterpret_cast<void*>(record.ExceptionInformation[1]);
			if (!OpenForReading(address))
				return EXCEPTION_CONTINUE_SEARCH;

			static std::mutex mutex;
			static std::array<const void*, kMaxLogged> seen{};
			static std::size_t seenCount = 0;
			{
				std::lock_guard lock(mutex);
				const auto end = seen.begin() + seenCount;
				if (seenCount == kMaxLogged || std::find(seen.begin(), end, record.ExceptionAddress) != end)
					return EXCEPTION_CONTINUE_EXECUTION;
				seen[seenCount++] = record.ExceptionAddress;
			}
			std::string callers;
			for (std::size_t i = first + 1; i < count && i <= first + kCallersShown; ++i)
				callers += fmt::format("{}{}", callers.empty() ? "" : " < ", Name(frames[i]));
			logger::warn("[PAGEHEAP] bad read of {} at {}, let through; callers: {}", static_cast<const void*>(address), Name(record.ExceptionAddress), callers.empty() ? "unknown" : callers);
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}

	void InstallPageHeapReads()
	{
		if (!Switches::Equals("CS_PAGE_HEAP_READS", "log"))
			return;
		AddVectoredExceptionHandler(1, &OnBadRead);
		logger::info("[PAGEHEAP] bad reads outside this DLL are logged and let through");
	}
}
