#pragma once

#include <cstddef>

#include <imgui.h>

/**
 * @brief Collects the issues the Home page's Needs Attention card shows: feature issues (rejected, obsolete or
 * mismatched feature files, failed Baselines), preset notices, integrity findings and the setting constraints features currently force on each other.
 *
 * Counts are refreshed at most every ThemeManager::Constants::ISSUES_REFRESH_SECONDS, so the header, footer and
 * Home dashboard can ask for them every frame.
 */
namespace IssuesPageRenderer
{
	/** @brief Number of feature issues FeatureIssues tracks. */
	size_t GetFeatureIssueCount();

	/** @brief Number of harmless preset notices. */
	size_t GetPresetNoticeCount();

	/** @brief Feature issues and preset notices together, for the header button and the status bar. */
	size_t GetIndicatorCount();

	/** @brief Colour of the shared indicator: error with any feature issue, warning with preset notices only. */
	ImVec4 GetIndicatorColor();

	/** @brief Number of settings another feature currently constrains. */
	size_t GetConstraintCount();

	/** @brief Integrity findings (modified shaders); 0 while the startup check is running. */
	size_t GetIntegrityIssueCount();

	/** @brief Feature issues, preset notices, integrity findings and active constraints. */
	size_t GetIssueCount();

	/** @brief True when there are feature issues, preset notices, integrity findings or active constraints. */
	bool HasIssues();

	/** @brief Draws the Active Setting Constraints label, description and table; each "Constrained By" cell opens its first source feature. */
	void RenderConstraintsSection();
}
