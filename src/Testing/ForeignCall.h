#pragma once

#if !defined(CS_RELEASE_PROFILE)

#	include "EnginePorts/Tripwire/Tripwire.h"

#	include <Windows.h>

#	include <algorithm>
#	include <array>
#	include <cstdint>
#	include <cstring>
#	include <string_view>
#	include <unordered_map>

/**
 * @brief Test commands' calls made as another plugin's: through a stub whose return address is in no module, so Tripwire takes the
 * caller for another plugin (ForeignDraws). Main thread. Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignCall
{
	namespace Tripwire = RenderGraph::Engine::Tripwire;

	/**
	 * @brief A call stub in an executable page of its own: it calls the target with up to nine arguments, so the target's return
	 * address is in the stub, in no module. Tripwire then takes the caller for another plugin.
	 *   mov r11, target; sub rsp, 48h; copy arguments 5 to 9 below; call r11; add rsp, 48h; ret
	 */
	inline void* Stub(void* a_target)
	{
		static std::unordered_map<void*, void*> s_stubs;
		if (const auto found = s_stubs.find(a_target); found != s_stubs.end())
			return found->second;
		static std::uint8_t* s_page = nullptr;
		static std::size_t s_used = 0;
		constexpr std::size_t kPage = 4096;
		constexpr std::size_t kStride = 96;
		// clang-format off
		std::array<std::uint8_t, 81> code{
			0x49, 0xBB, 0, 0, 0, 0, 0, 0, 0, 0,              // mov r11, target
			0x48, 0x83, 0xEC, 0x48,                          // sub rsp, 48h
			0x48, 0x8B, 0x44, 0x24, 0x70,                    // mov rax, [rsp+70h]   (argument 5)
			0x48, 0x89, 0x44, 0x24, 0x20,                    // mov [rsp+20h], rax
			0x48, 0x8B, 0x44, 0x24, 0x78,                    // mov rax, [rsp+78h]   (argument 6)
			0x48, 0x89, 0x44, 0x24, 0x28,                    // mov [rsp+28h], rax
			0x48, 0x8B, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00,  // mov rax, [rsp+80h]   (argument 7)
			0x48, 0x89, 0x44, 0x24, 0x30,                    // mov [rsp+30h], rax
			0x48, 0x8B, 0x84, 0x24, 0x88, 0x00, 0x00, 0x00,  // mov rax, [rsp+88h]   (argument 8)
			0x48, 0x89, 0x44, 0x24, 0x38,                    // mov [rsp+38h], rax
			0x48, 0x8B, 0x84, 0x24, 0x90, 0x00, 0x00, 0x00,  // mov rax, [rsp+90h]   (argument 9)
			0x48, 0x89, 0x44, 0x24, 0x40,                    // mov [rsp+40h], rax
			0x41, 0xFF, 0xD3,                                // call r11
			0x48, 0x83, 0xC4, 0x48,                          // add rsp, 48h
			0xC3,                                            // ret
		};
		// clang-format on
		static_assert(kStride >= std::tuple_size_v<decltype(code)>);
		std::memcpy(code.data() + 2, &a_target, sizeof(a_target));
		if (!s_page || s_used + kStride > kPage) {
			s_page = static_cast<std::uint8_t*>(::VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
			s_used = 0;
			if (!s_page)
				return nullptr;
		}
		auto* stub = s_page + s_used;
		std::memcpy(stub, code.data(), code.size());
		s_used += kStride;
		::FlushInstructionCache(::GetCurrentProcess(), stub, code.size());
		s_stubs.emplace(a_target, stub);
		return stub;
	}

	/** @brief a_object's method a_name (its vtable slot by Tripwire's names), called through a stub. */
	template <class Fn>
	Fn Foreign(void* a_object, Tripwire::Kind a_kind, std::string_view a_name)
	{
		const auto names = Tripwire::SlotNames(a_kind);
		const auto found = std::ranges::find_if(names, [&](const char* a_slot) { return a_name == a_slot; });
		if (found == names.end())
			return nullptr;
		auto** vtable = *static_cast<void***>(a_object);
		return reinterpret_cast<Fn>(Stub(vtable[found - names.begin()]));
	}
}

#endif
