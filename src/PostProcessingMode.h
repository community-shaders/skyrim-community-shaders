#pragma once

#include <functional>
#include <span>

/** @brief Picks the one post-processing pipeline that drives the frame, keeping Post Processing and Effects 11 exclusive. */
namespace PostProcessingMode
{
	enum class Mode
	{
		Vanilla,
		PostProcessing,
		Effects11
	};

	/** @brief Effects 11 when UseEffect is on with a loaded preset, else Post Processing unless bypassed, else the game's own. */
	Mode Get();

	/** @brief Enables the chosen pipeline and disables the other.
	 *  @return False, changing nothing, when the mode's pipeline cannot run (not loaded, or Effects 11 without a preset). */
	bool Set(Mode mode);

	/** @brief Reads the saved mode from the "General" section, defaulting to what is installed (Effects 11 with a preset, else Post Processing, else Vanilla);
	 *  a preset pack applied after the last save overrides it with the pipeline the pack chose. Applied fully by ApplyPending(). */
	void Load(const json& a_general);

	/** @brief Writes the chosen mode into the user settings "General" section once it is known, even while its pipeline cannot run. */
	void Save(json& a_general);

	/** @brief Whether the mode read by Load() will apply as Vanilla; known before Effects 11 is ready, since only an explicit Vanilla choice resolves to it. */
	bool IsVanillaPending();

	/** @brief Applies a mode read by Load() once Effects 11 is ready, running the installed default while its pipeline cannot. */
	void ApplyPending();

	/** @brief Runs the installed default while Effects 11's preset does not work, as a start without a preset does, and keeps the choice for ReturnHeld(). */
	void LeaveEffects11();

	/** @brief Back to the chosen mode once its pipeline can run again, such as after a repaired preset was reloaded. */
	void ReturnHeld();

	/** @brief Applies a mode re-read after startup right away, since nothing else would without Effects 11 loaded. */
	void ApplyReloaded();

	/** @brief A button anchored to the right of the selector, as tall as it. */
	struct SelectorAction
	{
		const char* label = nullptr;
		const char* tooltip = nullptr;
		/** @brief Tabler glyph (ICON_TI_*) before the label, or null for a text-only button. */
		const char* icon = nullptr;
		std::function<void()> onClick;
	};

	/**
	 * @brief Draws the Vanilla / Post Processing / Effects 11 selector shared by both feature menus.
	 * @param actions Buttons for the page (open its editor, its presets), drawn right-aligned on the selector's row
	 *        in the given order. Actions without a label are skipped.
	 */
	void DrawSelector(std::span<const SelectorAction> actions = {});
}
