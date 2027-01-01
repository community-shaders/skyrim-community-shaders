#pragma once

#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Base class for Skyrim engine bug fixes applied via binary patching.
 *
 * Subclasses implement Install() to hook or patch specific engine issues.
 * Fixes are registered in static lists and batch-installed at the appropriate load stage.
 */
struct EngineFix
{
	virtual ~EngineFix() = default;

	/** @brief Returns the human-readable name of this fix (used in log messages). */
	virtual std::string GetName() = 0;

	enum class Result
	{
		Applied,
		NotNeeded,  // nothing to fix here, for example on this game version
		Refused,    // the engine's code is not what the fix expects; Install has logged why
	};

	/** @brief Applies the engine fix. A fix is optional: one that can't be applied says why (Refuse), and the game goes on without it. */
	virtual Result Install() = 0;

	/** @brief Installs all fixes registered for the post-post-load stage. */
	static void InstallOnPostPostLoadFixes();
	/** @brief Installs all fixes registered for the data-loaded stage. */
	static void InstallOnDataLoadedFixes();

protected:
	Result Refuse(std::string_view a_reason);

	/** @brief Whether every one of these detours went in: stl::detour_thunk leaves func null when it fails. */
	template <class... Hooks>
	static bool Detoured()
	{
		return ((Hooks::func.address() != 0) && ...);
	}

private:
	static const std::vector<EngineFix*>& GetOnPostPostLoadFixesList();
	static const std::vector<EngineFix*>& GetOnDataLoadedFixesList();
	static void InstallFixes(const std::vector<EngineFix*>& fixes);
};
