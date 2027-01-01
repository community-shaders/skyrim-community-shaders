#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <string>

/** @brief Whose code an address lies in, where the jumps of hooks lead from it, and what to call it in the log. Any thread. */
namespace Util::CodeAddress
{
	bool IsReadable(const void* a_address, std::size_t a_size) noexcept;

	bool IsExecutable(const void* a_address) noexcept;

	/** @brief In CS's own module. */
	bool IsOwnCode(const void* a_address) noexcept;

	/** @brief In the game's module. */
	bool IsGameCode(const void* a_address) noexcept;

	/** @brief The most bytes JumpTarget reads. */
	inline constexpr std::size_t kLongestJump = 12;

	/** @brief The target of the jump a_code starts with, or null. kLongestJump bytes must be readable. */
	const void* JumpTarget(const void* a_code) noexcept;

	/** @brief Through the jumps at a_address, a few at most. It may be any number, since a scan takes bytes that only look like a branch. */
	const void* FollowJumps(const void* a_address) noexcept;

	/** @brief As FollowJumps, but only past code without unwind data, such as a hook library's trampoline. a_code must be code. */
	const void* PastStubs(const void* a_code) noexcept;

	/** @brief The start of the function a_address lies in, from its unwind data, or null. */
	const void* FunctionStart(const void* a_address) noexcept;

	/** @brief The Address Library ID of the game function holding a_address and the offset in it. */
	bool GameFunction(const void* a_address, std::uint64_t& a_id, std::uint64_t& a_within);

	/** @brief The file name of the module a_address lies in. */
	std::string ModuleNameAt(const void* a_address);

	/** @brief The module and offset of a code address, with the Address Library ID and offset for game code. */
	std::string Describe(const void* a_address);

	/** @brief The module and offset a code address leads to, past the jump stubs of hook libraries. */
	std::string DescribeTarget(const void* a_address);

	/** @name The same for an address kept as a number
	 * @{ */
	inline bool IsReadable(std::uintptr_t a_address, std::size_t a_size) noexcept { return IsReadable(reinterpret_cast<const void*>(a_address), a_size); }
	inline bool IsExecutable(std::uintptr_t a_address) noexcept { return IsExecutable(reinterpret_cast<const void*>(a_address)); }
	inline bool IsOwnCode(std::uintptr_t a_address) noexcept { return IsOwnCode(reinterpret_cast<const void*>(a_address)); }
	inline bool IsGameCode(std::uintptr_t a_address) noexcept { return IsGameCode(reinterpret_cast<const void*>(a_address)); }
	inline std::uintptr_t FollowJumps(std::uintptr_t a_address) noexcept
	{
		return reinterpret_cast<std::uintptr_t>(FollowJumps(reinterpret_cast<const void*>(a_address)));
	}
	/** @} */
}
