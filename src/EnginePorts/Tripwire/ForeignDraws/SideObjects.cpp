#include "EnginePorts/Tripwire/ForeignDraws/SideObjects.h"

#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/Tripwire.h"

#include <intrin.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideObjects
{
	namespace
	{
		using GetDeviceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceChild*, ID3D11Device**);

		constexpr std::size_t kGetDeviceSlot = 3;  // ID3D11DeviceChild's first method after IUnknown's
		constexpr std::size_t kMaxClasses = 64;    // D3D11 has about 30 kinds of device children

		/** @brief One patched class. Written before its slot is patched, then never changed. */
		struct PatchedClass
		{
			std::atomic<void**> vtable{ nullptr };
			GetDeviceFn original = nullptr;
			HMODULE module = nullptr;  // whose image holds the vtable: the side device's own code
		};

		struct PatchedClasses
		{
			std::mutex lock;  // writers only
			std::array<PatchedClass, kMaxClasses> classes;
			std::atomic<ID3D11Device*> side{ nullptr };
			bool full = false;
		};
		PatchedClasses& GetPatched()
		{
			static auto* patched = new PatchedClasses;  // never destroyed: plugins release objects during shutdown
			return *patched;
		}

		HMODULE SideModuleAt(const void* a_address)
		{
			HMODULE module = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module);
			return module;
		}

		/** @brief Whether a_module was loaded from the Windows folder: D3D11, DXGI, Direct2D, video and the drivers. */
		bool IsSystemCode(HMODULE a_module)
		{
			static const std::wstring windows = [] {
				wchar_t path[MAX_PATH]{};
				const UINT length = ::GetSystemWindowsDirectoryW(path, MAX_PATH);
				std::wstring folder(path, length < MAX_PATH ? length : 0);
				if (!folder.empty() && folder.back() != L'\\')
					folder += L'\\';
				return folder;
			}();
			wchar_t path[MAX_PATH]{};
			const DWORD length = ::GetModuleFileNameW(a_module, path, MAX_PATH);
			return !windows.empty() && length >= windows.size() && ::_wcsnicmp(path, windows.c_str(), windows.size()) == 0;
		}

		/**
		 * @brief Whether the code at a_caller belongs to another plugin. The verdict of a call site never changes, so it is kept: an
		 * entry holds the address shifted left by one and the verdict in the low bit.
		 */
		bool IsPluginCode(const void* a_caller)
		{
			static std::array<std::atomic<std::uint64_t>, 256> s_verdicts{};
			const auto address = reinterpret_cast<std::uint64_t>(a_caller);
			auto& kept = s_verdicts[(address ^ (address >> 8)) % s_verdicts.size()];
			if (const auto value = kept.load(std::memory_order_relaxed); value >> 1 == address)
				return (value & 1) != 0;
			bool plugin = !IsOwnCode(a_caller) && !IsGameCode(a_caller);
			// Code in no module is a plugin's: a hook library's trampoline or a script engine's.
			if (const HMODULE module = plugin ? SideModuleAt(a_caller) : nullptr) {
				plugin = !IsSystemCode(module);
				for (const auto& entry : GetPatched().classes) {
					if (!entry.vtable.load(std::memory_order_acquire))
						break;
					if (entry.module == module)
						plugin = false;
				}
			}
			kept.store(address << 1 | (plugin ? 1u : 0u), std::memory_order_relaxed);
			return plugin;
		}

		/** @brief The patched GetDevice of class Index. Each class has its own, so an object whose vtable another tool copied still finds its original. */
		template <std::size_t Index>
		void STDMETHODCALLTYPE GetDeviceHook(ID3D11DeviceChild* a_this, ID3D11Device** a_out)
		{
			const void* const caller = _ReturnAddress();
			auto& patched = GetPatched();
			patched.classes[Index].original(a_this, a_out);
			if (!a_out || !*a_out || *a_out != patched.side.load(std::memory_order_acquire) || !IsPluginCode(caller))
				return;
			auto* const engine = EngineDevice();
			if (!engine)
				return;
			engine->AddRef();
			std::exchange(*a_out, engine)->Release();
		}

		template <std::size_t... Index>
		constexpr std::array<GetDeviceFn, sizeof...(Index)> MakeHooks(std::index_sequence<Index...>)
		{
			return { { &GetDeviceHook<Index>... } };
		}
		constexpr auto kHooks = MakeHooks(std::make_index_sequence<kMaxClasses>{});

		bool IsAdopted(const PatchedClasses& a_patched, void** a_vtable)
		{
			for (const auto& entry : a_patched.classes) {
				auto** const known = entry.vtable.load(std::memory_order_acquire);
				if (known == a_vtable)
					return true;
				if (!known)
					break;
			}
			return false;
		}
	}

	void Adopt(ID3D11Device* a_side, ID3D11DeviceChild* a_object)
	{
		if (!a_side || !a_object || IsHandle(a_object))
			return;
		auto** const vtable = *reinterpret_cast<void***>(a_object);
		auto& patched = GetPatched();
		if (IsAdopted(patched, vtable))
			return;
		std::lock_guard guard(patched.lock);
		if (IsAdopted(patched, vtable) || patched.full)
			return;
		// The system's contexts carry a vtable of their own on the heap, which a patch would not outlive. A plugin gets no context
		// of the side device there.
		MEMORY_BASIC_INFORMATION memory{};
		if (!::VirtualQuery(vtable, &memory, sizeof(memory)) || memory.Type != MEM_IMAGE)
			return;
		std::size_t index = 0;
		while (index < kMaxClasses && patched.classes[index].vtable.load(std::memory_order_relaxed))
			++index;
		if (index == kMaxClasses) {
			patched.full = true;
			logger::warn("[ORG] foreign draws: more than {} classes of side device objects; GetDevice on the others gives plugins the side device", kMaxClasses);
			return;
		}
		auto& entry = patched.classes[index];
		void** const slot = vtable + kGetDeviceSlot;
		entry.original = reinterpret_cast<GetDeviceFn>(*slot);
		entry.module = SideModuleAt(vtable);
		patched.side.store(a_side, std::memory_order_release);
		DWORD protection = 0;
		if (!::VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) {
			patched.full = true;
			logger::warn("[ORG] foreign draws: a side device class could not be patched (error {}); GetDevice gives plugins the side device", ::GetLastError());
			return;
		}
		entry.vtable.store(vtable, std::memory_order_release);
		::InterlockedExchangePointer(slot, reinterpret_cast<void*>(kHooks[index]));
		DWORD ignored = 0;
		::VirtualProtect(slot, sizeof(*slot), protection, &ignored);
		if (index == 0)
			logger::info("[ORG] foreign draws: plugins' own D3D11 objects answer GetDevice with the engine's device ({} patched)", ModuleNameAt(vtable));
	}
}
