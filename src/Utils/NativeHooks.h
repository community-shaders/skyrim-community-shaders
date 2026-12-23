#pragma once

#include <atomic>
#include <cstdint>
#include <typeinfo>

/**
* @brief What becomes of each of CS's hooks on the engine's rendering where CS drives the frame (RenderGraph::Engine::DrivesFrame).
*
* The engine's Main::RenderScene is not entered there, so a hook on what it calls installs without an error and then never runs.
* Each such hook therefore says, where it is installed, which of these it is:
*
* - Reached: it runs there too. Its thunk calls Fired. One that never ran although the world was drawn is reported at exit, in the
*   log and under "native_hooks" in cs-test's status file.
* - ReplacedBy: a port does its work. The hook may still run, with nothing left to do.
* - NotNeeded: its work has no purpose there.
*
* tools/check-native-hooks.py fails on a hook without a declaration. A hook that no graph mode installs needs none.
* Release builds keep nothing of this: every call is empty.
*/
namespace NativeHooks
{
#if !defined(CS_RELEASE_PROFILE)
	enum class Status : std::uint8_t
	{
		Undeclared,
		Reached,
		ReplacedBy,
		NotNeeded,
	};

	struct Entry
	{
		std::atomic<Status> status{ Status::Undeclared };
		std::atomic<bool> fired{ false };
		const std::type_info* hook = nullptr;
		const char* detail = nullptr;  // the condition, the port or the reason
		Entry* next = nullptr;
	};

	template <class Hook>
	inline constinit Entry entryOf{};

	/** @brief Any thread. The first declaration of a hook stays. */
	void Declare(Entry& a_entry, const std::type_info& a_hook, Status a_status, const char* a_detail);

	/** @brief The world was drawn by CS's driver, so every Reached hook without a condition should have run by the exit. Render thread. */
	void NoteWorldFrame();
#else
	inline void NoteWorldFrame() {}
#endif

	/**
	* @brief Beside the install: these hooks run in native too, and their thunks call Fired. a_when names what a session must contain
	* for them to run ("first person"); without it, every session that draws the world runs them. A literal.
	*/
	template <class... Hook>
	void Reached([[maybe_unused]] const char* a_when = nullptr)
	{
#if !defined(CS_RELEASE_PROFILE)
		(Declare(entryOf<Hook>, typeid(Hook), Status::Reached, a_when), ...);
#endif
	}

	/** @brief Beside the install: the native port a_port does these hooks' work. A literal. */
	template <class... Hook>
	void ReplacedBy([[maybe_unused]] const char* a_port)
	{
#if !defined(CS_RELEASE_PROFILE)
		(Declare(entryOf<Hook>, typeid(Hook), Status::ReplacedBy, a_port), ...);
#endif
	}

	/** @brief Beside the install: native has no use for these hooks' work. a_reason is a literal. */
	template <class... Hook>
	void NotNeeded([[maybe_unused]] const char* a_reason)
	{
#if !defined(CS_RELEASE_PROFILE)
		(Declare(entryOf<Hook>, typeid(Hook), Status::NotNeeded, a_reason), ...);
#endif
	}

	/** @brief A Reached hook's thunk, any thread: it ran. */
	template <class Hook>
	void Fired()
	{
#if !defined(CS_RELEASE_PROFILE)
		auto& fired = entryOf<Hook>.fired;
		if (!fired.load(std::memory_order_relaxed))
			fired.store(true, std::memory_order_relaxed);
#endif
	}
}
