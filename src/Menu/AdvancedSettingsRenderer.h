#pragma once

#include "Menu/SettingsSections.h"

#include <span>

/**
 * @brief Draws the Advanced sections of the Settings page (see SettingsPageRenderer): developer tools,
 * logging, shader debugging and A/B testing, plus the compiler controls of Shaders & Cache.
 */
class AdvancedSettingsRenderer
{
public:
	/** @brief Searchable setting labels of the sections drawn here. */
	static std::span<const SettingsSearchEntry> GetSearchIndex();

	/** @brief Compiler thread counts, Dump Shaders and Clear Shader Cache, drawn in the Shaders & Cache section. */
	static void RenderCompilerSection();
	/** @brief Log level, shader defines, and the log and ini dump buttons. */
	static void RenderLoggingSection();
	/** @brief Shader replacement toggles and the shader blocking switch. */
	static void RenderShaderDebugSection();
	/** @brief The shaders used in recent frames, with the blocked shader's details; a row click blocks that shader. */
	static void RenderActiveShadersSection();
	/** @brief Developer mode, file watcher, compiler flags, the content store and build statistics. */
	static void RenderDeveloperSection();
	/** @brief The simulation: with the lane or without it, from the next start, and the lane's rate. */
	static void RenderSimulationSection();
	/** @brief A/B testing controls. */
	static void RenderTestingSection();

	/**
	 * @brief Puts the player in a known test scene: fast, invulnerable, no collision, time paused at noon, in Whiterun
	 * under a forced weather. Does nothing unless a game is loaded and a menu is open (the console needs both).
	 */
	static void RunTestConditions();

	/** @brief Tooltip for the Test Conditions button, listing the console commands it runs. */
	static const char* GetTestConditionsTooltip();

	/**
	 * @brief Stills the world in place for development and agents: fast, no AI or collision, time paused at noon,
	 * forced weather, idle camera spin off. Unlike Test Conditions it does not teleport the player.
	 */
	static void RunDevelopmentConditions();

	/** @brief Tooltip for the Development Conditions button, listing what it sets. */
	static const char* GetDevelopmentConditionsTooltip();

	/** @brief Clears the once-per-game state, so the next Development Conditions run reapplies tai and tcl. Call on game load and reset. */
	static void ResetDevelopmentConditionsState();
};
