#pragma once

#include <cstdint>
#include <shared_mutex>

/**
* @brief The game can free every form and load them again without a restart: Main::ResetGame with Main::fullReset set, from the
* Creations menu, a save that needs inactive content or the console's ForceReset. The new forms are other objects, and their IDs can
* change with the load order. SKSE sends no message for it.
*
* So a TESForm pointer is not good for the session. Best is to keep none: look the form up by ID where it is used. What must keep
* pointers, or data built from forms, registers a Client. A worker that reads forms holds a Reading while it does.
*/
namespace Util::FormReload
{
	/** @brief Both run on the main thread, with the render thread parked. Either may be null. No Reading is held or given during drop. */
	struct Client
	{
		const char* name = "";
		void (*drop)() = nullptr;    // the forms are still there: let go of every pointer to one, and end the work that reads them
		void (*reload)() = nullptr;  // the new forms are loaded
	};

	/** @brief Main thread, once: hooks Main::ResetGame. a_finishFrame ends the engine's jobs of the frame before, which read forms. */
	void Install(void (*a_finishFrame)());

	/** @brief Main thread. Clients are called in the order they registered. */
	void Register(const Client& a_client);

	/** @brief Any thread. How many times the forms were loaded again: data built under another number is of forms that are gone. */
	std::uint32_t Generation() noexcept;

	/**
	* @brief Main thread or its frame's jobs: whether a_reference still names forms that were freed. The player object outlives a reload
	* and keeps its old race and base until a save or a new game loads, and other plugins' tasks can still touch its 3D by then.
	*/
	bool HoldsFreedForms(const RE::TESObjectREFR& a_reference);

	/**
	* @brief A worker's or the menu's hold on the game's forms, which the main thread waits for before it frees them, so keep it short. It
	* never waits: it is false while the forms are being loaded again. The loading screen draws the menu meanwhile, on a thread of its own.
	*/
	class Reading
	{
	public:
		Reading();
		explicit operator bool() const noexcept { return lock.owns_lock(); }

	private:
		std::shared_lock<std::shared_mutex> lock;
	};
}
