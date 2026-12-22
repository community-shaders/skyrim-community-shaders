#pragma once

#include <shared_mutex>
#include <new>
void* operator new[](size_t size, const char* pName, int flags, unsigned debugFlags, const char* file, int line);
void* operator new[](size_t size, size_t alignment, size_t alignmentOffset, const char* pName, int flags,
	unsigned debugFlags, const char* file, int line);

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <xbyak/xbyak.h>

#include <detours/detours.h>

#include <fmt/format.h>

#ifdef NDEBUG
#	include <spdlog/sinks/basic_file_sink.h>
#else
#	include <spdlog/sinks/msvc_sink.h>
#endif

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#ifndef TRACY_SUPPORT
	#undef TRACY_ENABLE
#endif

using namespace std::literals;

// Defined in src/Utils/VTableHookFallback.cpp
namespace Util
{
	std::uintptr_t VTableHookFallback(void* a_object, std::size_t a_idx, void* a_thunk, LONG a_detourError);
}

namespace stl
{
	using namespace SKSE::stl;

	template <class T, std::size_t Size = 5>
	void write_thunk_call(std::uintptr_t a_src)
	{
		auto& trampoline = SKSE::GetTrampoline();
		if (Size == 6) {
			T::func = *(uintptr_t*)trampoline.write_call<6>(a_src, T::thunk);
		} else {
			T::func = trampoline.write_call<Size>(a_src, T::thunk);
		}
	}

	template <class F, size_t index, class T>
	void write_vfunc()
	{
		REL::Relocation<std::uintptr_t> vtbl{ F::VTABLE[index] };
		T::func = vtbl.write_vfunc(T::size, T::thunk);
	}

	template <std::size_t idx, class T>
	void write_vfunc(REL::VariantID id)
	{
		REL::Relocation<std::uintptr_t> vtbl{ id };
		T::func = vtbl.write_vfunc(idx, T::thunk);
	}

	template <std::size_t idx, class T>
	void write_vfunc(REL::VariantOffset offset)
	{
		REL::Relocation<std::uintptr_t> vtbl{ offset };
		T::func = vtbl.write_vfunc(idx, T::thunk);
	}

	template <class T>
	void write_thunk_jmp(std::uintptr_t a_src)
	{
		auto& trampoline = SKSE::GetTrampoline();
		T::func = trampoline.write_branch<5>(a_src, T::thunk);
	}

	template <class F, class T>
	void write_vfunc()
	{
		write_vfunc<F, 0, T>();
	}

	/** @brief Attaches every {target, thunk} pair in one transaction: all of them, or none when it returns an error. */
	inline LONG detour_attach_all(std::initializer_list<std::pair<PVOID*, PVOID>> a_detours)
	{
		LONG result = DetourTransactionBegin();
		if (result != NO_ERROR) {
			// Begin can claim the transaction before failing; release it for later hooks.
			DetourTransactionAbort();
			return result;
		}
		// A failed thread update must abort too, or the transaction commits and skips the fallback.
		result = DetourUpdateThread(GetCurrentThread());
		for (const auto& [target, thunk] : a_detours)
			if (result == NO_ERROR)
				result = DetourAttach(target, thunk);
		if (result == NO_ERROR)
			result = DetourTransactionCommit();
		else
			DetourTransactionAbort();
		return result;
	}

	inline LONG detour_attach(PVOID* a_target, PVOID a_thunk)
	{
		return detour_attach_all({ std::pair{ a_target, a_thunk } });
	}

	/** @brief Detours the functions at a_addresses to the hooks T, in order: all of them, or none when it returns false. */
	template <class... T>
	bool detour_thunks(const std::array<std::uintptr_t, sizeof...(T)>& a_addresses)
	{
		std::size_t next = 0;
		((T::func = a_addresses[next++]), ...);
		const auto result = detour_attach_all({ std::pair{ reinterpret_cast<PVOID*>(&T::func), reinterpret_cast<PVOID>(T::thunk) }... });
		if (result == NO_ERROR)
			return true;
		SKSE::log::error("Detour attach failed for {} functions from 0x{:X} (error {})", a_addresses.size(), a_addresses.front(), result);
		((T::func = 0), ...);
		return false;
	}

	template <class T>
	void detour_thunk(std::uintptr_t a_address)
	{
		T::func = a_address;
		const auto result = detour_attach(reinterpret_cast<PVOID*>(&T::func), reinterpret_cast<PVOID>(T::thunk));
		if (result != NO_ERROR) {
			SKSE::log::error("Detour attach failed at 0x{:X} (error {})", a_address, result);
			// Leave func null so callers checking it see the hook is not installed.
			T::func = 0;
		}
	}

	template <class T>
	void detour_thunk(REL::RelocationID a_relId)
	{
		detour_thunk<T>(a_relId.address());
	}

	template <class T>
	void detour_thunk_ignore_func(REL::RelocationID a_relId)
	{
		auto target = reinterpret_cast<PVOID>(a_relId.address());
		if (const auto result = detour_attach(&target, reinterpret_cast<PVOID>(T::thunk)); result != NO_ERROR)
			SKSE::log::error("Detour attach failed at 0x{:X} (error {})", a_relId.address(), result);
	}

	// a_original: detour this function instead of the slot's current one (0 = current)
	template <std::size_t idx, class T>
	void detour_vfunc(void* target, std::uintptr_t a_original = 0)
	{
		auto vtable = *reinterpret_cast<uintptr_t**>(target);
		T::func = a_original ? a_original : vtable[idx];
		const auto result = detour_attach(reinterpret_cast<PVOID*>(&T::func), reinterpret_cast<PVOID>(T::thunk));
		if (result != NO_ERROR)
			T::func = Util::VTableHookFallback(target, idx, reinterpret_cast<PVOID>(T::thunk), result);
	}
}

namespace logger = SKSE::log;

namespace util
{
	using SKSE::stl::report_and_fail;
}

#include "Plugin.h"
#include <wrl/client.h>
#include <wrl/event.h>

#include <DirectXColors.h>
#include <DirectXMath.h>

namespace DX
{
	// Helper class for COM exceptions
	class com_exception : public std::exception
	{
	public:
		explicit com_exception(HRESULT hr) noexcept :
			result(hr) {}

		const char* what() const override
		{
			static char s_str[64] = {};
			sprintf_s(s_str, "Failure with HRESULT of %08X", static_cast<unsigned int>(result));
			return s_str;
		}

	private:
		HRESULT result;
	};

	// Helper utility converts D3D API failures into exceptions.
	inline void ThrowIfFailed(HRESULT hr)
	{
		if (FAILED(hr)) {
			throw com_exception(hr);
		}
	}
}

#include <ClibUtil/distribution.hpp>
#include <ClibUtil/editorID.hpp>
#include <ClibUtil/numeric.hpp>
#include <ClibUtil/rng.hpp>
#include <ClibUtil/simpleINI.hpp>

#include <imgui.h>

#include <nlohmann/json.hpp>
using json = nlohmann::json;

#include <magic_enum/magic_enum.hpp>

#include <EASTL/algorithm.h>
#include <EASTL/array.h>
#include <EASTL/bitset.h>
#include <EASTL/bonus/fixed_ring_buffer.h>
#include <EASTL/fixed_list.h>
#include <EASTL/fixed_slist.h>
#include <EASTL/fixed_vector.h>
#include <EASTL/functional.h>
#include <EASTL/hash_set.h>
#include <EASTL/map.h>
#include <EASTL/numeric_limits.h>
#include <EASTL/set.h>
#include <EASTL/shared_ptr.h>
#include <EASTL/string.h>
#include <EASTL/tuple.h>
#include <EASTL/unique_ptr.h>
#include <EASTL/unordered_map.h>
#include <EASTL/vector.h>

#include <ankerl/unordered_dense.h>
template <>
struct ankerl::unordered_dense::hash<std::string>
{
	using is_transparent = void;  // enable heterogeneous overloads
	using is_avalanching = void;  // mark class as high quality avalanching hash

	[[nodiscard]] auto operator()(std::string_view str) const noexcept -> uint64_t
	{
		return ankerl::unordered_dense::hash<std::string_view>{}(str);
	}
};

#include "SimpleMath.h"

using float2 = DirectX::SimpleMath::Vector2;
using float3 = DirectX::SimpleMath::Vector3;
using float4 = DirectX::SimpleMath::Vector4;
using float4x4 = DirectX::SimpleMath::Matrix;
using uint = uint32_t;

#include "Globals.h"
#include "Profiler.h"
#include "Util.h"
#include "Feature.h"
#include "Buffer.h"
#include "EngineFix.h"
