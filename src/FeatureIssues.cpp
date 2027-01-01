#include "FeatureIssues.h"
#include "Feature.h"

#include "CSEditor/Browser/BrowserWidgets.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/MenuIcons.h"
#include "State.h"
#include "Util.h"
#include "Utils/UI.h"

namespace FeatureIssues
{
	// Forward declarations
	static void DrawFeatureIssue(const FeatureIssueInfo& issue, const ImVec4& color);
	static bool IsVersionMismatchForCoreFeature(const FeatureIssueInfo& issue);

	// Static storage for feature issues
	static std::vector<FeatureIssueInfo> s_featureIssues;
	static std::string s_pendingIssueRemoval;
	static std::vector<PresetNotice> s_presetNotices;

	// Cache for feature lookup to avoid repeated iterations
	struct FeatureLookupCache
	{
		std::unordered_map<std::string, Feature*> featuresByShortName;
		bool initialized = false;

		void Initialize()
		{
			if (initialized)
				return;

			const auto& features = Feature::GetFeatureList();
			for (auto* feature : features) {
				featuresByShortName[feature->GetShortName()] = feature;
			}
			initialized = true;
		}

		Feature* FindFeature(const std::string& shortName)
		{
			Initialize();
			auto it = featuresByShortName.find(shortName);
			return (it != featuresByShortName.end()) ? it->second : nullptr;
		}
	};

	static FeatureLookupCache s_featureLookupCache;

	// Known obsolete features data
	static const std::map<std::string, FeatureIssueInfo> s_obsoleteFeatureData = {
		{ "ComplexParallaxMaterials", { .shortName = "ComplexParallaxMaterials",
										  .displayName = "Complex Parallax Materials",
										  .rejectionReason = "Integrated into ExtendedMaterials feature",
										  .replacementFeature = "ExtendedMaterials",
										  .userMessage = "This functionality is now built into Community Shaders. Remove the old feature as it's no longer needed.",
										  .removedInVersion = { 1, 0, 0 },
										  .modifiedShaderDirectory = false,
										  .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "TreeLODLighting", { .shortName = "TreeLODLighting",
								 .displayName = "Tree LOD Lighting",
								 .rejectionReason = "Functionality integrated into base CS lighting system",
								 .replacementFeature = "",
								 .userMessage = "This functionality is now built into Community Shaders. Remove the old feature as it's no longer needed.",
								 .removedInVersion = { 1, 0, 0 },
								 .modifiedShaderDirectory = true,
								 .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "WaterBlending", { .shortName = "WaterBlending",
							   .displayName = "Water Blending",
							   .rejectionReason = "Replaced by unified WaterEffects feature",
							   .replacementFeature = "WaterEffects",
							   .userMessage = "Water blending functionality is now part of WaterEffects. Install WaterEffects instead for comprehensive water improvements.",
							   .removedInVersion = { 1, 0, 0 },
							   .modifiedShaderDirectory = true,
							   .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "WaterCaustics", { .shortName = "WaterCaustics",
							   .displayName = "Water Caustics",
							   .rejectionReason = "Replaced by unified WaterEffects feature",
							   .replacementFeature = "WaterEffects",
							   .userMessage = "Water caustics functionality is now part of WaterEffects. Install WaterEffects instead for comprehensive water improvements.",
							   .removedInVersion = { 1, 0, 0 },
							   .modifiedShaderDirectory = true,
							   .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "WaterParallax", { .shortName = "WaterParallax",
							   .displayName = "Water Parallax",
							   .rejectionReason = "Replaced by unified WaterEffects feature",
							   .replacementFeature = "WaterEffects",
							   .userMessage = "Water parallax functionality is now part of WaterEffects. Install WaterEffects instead for comprehensive water improvements.",
							   .removedInVersion = { 1, 0, 0 },
							   .modifiedShaderDirectory = true,
							   .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "DistantTreeLighting", { .shortName = "DistantTreeLighting",
									 .displayName = "Distant Tree Lighting",
									 .rejectionReason = "Replaced by TreeLODLighting, which was later integrated into CS core",
									 .replacementFeature = "",
									 .userMessage = "This functionality is now built into Community Shaders. Remove the old feature as it's no longer needed.",
									 .removedInVersion = { 0, 8, 0 },
									 .modifiedShaderDirectory = true,
									 .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "DynamicCubemaps", { .shortName = "DynamicCubemaps",
								 .displayName = "Dynamic Cubemaps",
								 .rejectionReason = "Replaced by RTGI",
								 .replacementFeature = "RTGI",
								 .userMessage = "Reflections are now part of RTGI. Remove the old feature as it's no longer needed.",
								 .removedInVersion = { 2, 3, 0 },
								 .modifiedShaderDirectory = false,
								 .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "ScreenSpaceGI", { .shortName = "ScreenSpaceGI",
							   .displayName = "Screen Space GI",
							   .rejectionReason = "Replaced by RTGI",
							   .replacementFeature = "RTGI",
							   .userMessage = "Indirect light and ambient occlusion are now part of RTGI. Remove the old feature as it's no longer needed.",
							   .removedInVersion = { 2, 3, 0 },
							   .modifiedShaderDirectory = false,
							   .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "Skylighting", { .shortName = "Skylighting",
							 .displayName = "Skylighting",
							 .rejectionReason = "Replaced by RTGI",
							 .replacementFeature = "RTGI",
							 .userMessage = "Light from the sky is now part of RTGI. Remove the old feature as it's no longer needed.",
							 .removedInVersion = { 2, 3, 0 },
							 .modifiedShaderDirectory = false,
							 .issueType = FeatureIssueInfo::IssueType::OBSOLETE } },
		{ "RainRefraction", { .shortName = "RainRefraction",
								.displayName = "Rain Refraction",
								.rejectionReason = "Renamed to Real Rain",
								.replacementFeature = "RealRain",
								.userMessage = "Rain Refraction is now Real Rain and your settings carry over. Remove the old Rain Refraction files.",
								.removedInVersion = { 2, 1, 0 },
								.modifiedShaderDirectory = false,
								.issueType = FeatureIssueInfo::IssueType::OBSOLETE } }
	};

	const std::vector<FeatureIssueInfo>& GetFeatureIssues()
	{
		return s_featureIssues;
	}

	void ClearFeatureIssues()
	{
		s_featureIssues.clear();
	}

	void AddPresetNotice(PresetNotice notice)
	{
		s_presetNotices.push_back(std::move(notice));
	}

	void ClearPresetFileNotices()
	{
		std::erase_if(s_presetNotices, [](const PresetNotice& notice) { return !notice.keepOnRefresh; });
	}

	size_t GetPresetNoticeCount()
	{
		return s_presetNotices.size();
	}

	void DismissPresetNotices()
	{
		s_presetNotices.clear();
	}

	void DrawPresetNotices()
	{
		Util::Text::WrappedSecondary("%s", T("menu.issues.preset_notices_desc", "Nothing is broken. Some outdated files or settings were skipped."));
		for (const auto& notice : s_presetNotices) {
			ImGui::Bullet();
			ImGui::SameLine();
			ImGui::TextWrapped("%s", notice.message().c_str());
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextWrapped("%s", notice.details().c_str());
		}
	}

	bool HasObsoleteShaderModifyingFeatures()
	{
		return std::any_of(s_featureIssues.begin(), s_featureIssues.end(),
			[](const auto& issue) {
				return issue.issueType == FeatureIssueInfo::IssueType::OBSOLETE && issue.ModifiedShaderDirectory();
			});
	}

	bool HasPotentialShaderModifyingFeatures()
	{
		return std::any_of(s_featureIssues.begin(), s_featureIssues.end(),
			[](const auto& issue) {
				return (issue.issueType == FeatureIssueInfo::IssueType::OBSOLETE && issue.ModifiedShaderDirectory()) ||
				       issue.issueType == FeatureIssueInfo::IssueType::UNKNOWN;
			});
	}

	FeatureFileInfo GetFeatureFileInfo(const std::string& featureName)
	{
		FeatureFileInfo info;
		info.featureName = featureName;
		info.latestTimestamp = std::filesystem::file_time_type::min();

		auto updateTimestamp = [&info](const std::filesystem::path& filePath) {
			try {
				auto timestamp = std::filesystem::last_write_time(filePath);
				if (timestamp > info.latestTimestamp) {
					info.latestTimestamp = timestamp;
					info.latestTimestampFile = filePath.string();
				}
			} catch (const std::filesystem::filesystem_error& e) {
				logger::warn("Error getting timestamp for {}: {}", filePath.string(), e.what());
			}
		};
		std::filesystem::path deployedIniPath = Util::PathHelpers::GetFeatureIniPath(featureName);
		std::filesystem::path deployedShaderDir = Util::PathHelpers::GetFeatureShaderPath(featureName);

		// Check for deployed INI file
		if (std::filesystem::exists(deployedIniPath)) {
			info.hasINI = true;
			info.iniPath = deployedIniPath.string();
			updateTimestamp(deployedIniPath);
		}

		// Check for deployed shader directory and HLSL files
		if (std::filesystem::exists(deployedShaderDir)) {
			info.hasDeployedFolder = true;
			info.deployedFolderPath = deployedShaderDir.string();
			updateTimestamp(deployedShaderDir);

			// Scan for HLSL files in deployed location
			try {
				for (const auto& hlslEntry : std::filesystem::recursive_directory_iterator(deployedShaderDir)) {
					if (hlslEntry.is_regular_file()) {
						std::string ext = hlslEntry.path().extension().string();
						if (ext == ".hlsl" || ext == ".hlsli") {
							info.hlslFiles.push_back(hlslEntry.path().string());
							updateTimestamp(hlslEntry.path());
						}
					}
				}
			} catch (const std::filesystem::filesystem_error& e) {
				logger::warn("Error scanning deployed shader directory {}: {}", deployedShaderDir.string(), e.what());
			}
		}

		info.timestampDisplay = info.latestTimestamp != std::filesystem::file_time_type::min() ?
		                            FormatFileTimestamp(info.latestTimestamp) :
		                            "No files found";
		return info;
	}

	std::string FormatFileTimestamp(std::filesystem::file_time_type timestamp)
	{
		try {
			auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
				timestamp - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
			auto time_t = std::chrono::system_clock::to_time_t(sctp);
			std::stringstream ss;
			ss << std::put_time(std::localtime(&time_t), "%Y-%m-%d %H:%M:%S");
			return ss.str();
		} catch (const std::exception& e) {
			logger::warn("Error formatting timestamp: {}", e.what());
			return "Unknown";
		}
	}

	void AddFeatureIssue(const std::string& shortName, const std::string& version,
		const std::string& reason, FeatureIssueInfo::IssueType issueType,
		const FeatureFileInfo& fileInfo, const std::string& minimumVersionRequired)
	{
		FeatureIssueInfo issue;
		issue.shortName = shortName;
		issue.version = version;
		issue.rejectionReason = reason;
		issue.issueType = issueType;
		issue.fileInfo = fileInfo;
		issue.minimumVersionRequired = minimumVersionRequired;

		// Check if this "unknown" feature is actually a known obsolete feature
		if (issueType == FeatureIssueInfo::IssueType::UNKNOWN) {
			if (auto it = s_obsoleteFeatureData.find(shortName); it != s_obsoleteFeatureData.end()) {
				// Convert to obsolete type and populate full info
				issue.issueType = FeatureIssueInfo::IssueType::OBSOLETE;
				issue.displayName = it->second.displayName;
				issue.replacementFeature = it->second.replacementFeature;
				issue.userMessage = it->second.userMessage;
				issue.removedInVersion = it->second.removedInVersion;
				issue.rejectionReason = it->second.rejectionReason;
				issue.modifiedShaderDirectory = it->second.modifiedShaderDirectory;

				// Log with obsolete-specific information
				logger::warn("Found obsolete feature INI: {} version {}", shortName, version);
				logger::info("  Reason: {}", issue.rejectionReason);
				if (!issue.replacementFeature.empty()) {
					logger::info("  Replacement: {}", issue.replacementFeature);
				}
				logger::info("  Action: {}", issue.userMessage);
			}
		}

		// For explicitly obsolete features, populate additional info from our data
		if (issueType == FeatureIssueInfo::IssueType::OBSOLETE) {
			if (auto it = s_obsoleteFeatureData.find(shortName); it != s_obsoleteFeatureData.end()) {
				issue.displayName = it->second.displayName;
				issue.replacementFeature = it->second.replacementFeature;
				issue.userMessage = it->second.userMessage;
				issue.removedInVersion = it->second.removedInVersion;
				issue.modifiedShaderDirectory = it->second.modifiedShaderDirectory;
			}
		}

		// Cache replacement feature information for efficient access (only if there's actually a replacement)
		if (!issue.replacementFeature.empty()) {
			Feature* replacementFeatureObj = s_featureLookupCache.FindFeature(issue.replacementFeature);
			if (replacementFeatureObj) {
				issue.replacementFeatureDisplayName = replacementFeatureObj->GetName();
				issue.replacementFeatureInstalled = replacementFeatureObj->loaded;
				issue.replacementFeatureModLink = replacementFeatureObj->IsCore() ? "" : replacementFeatureObj->GetFeatureModLink();
			} else {
				issue.replacementFeatureDisplayName = issue.replacementFeature;  // Fallback to short name
				issue.replacementFeatureInstalled = false;
				issue.replacementFeatureModLink = "";
			}
		} else {
			// For version mismatch features without replacement, cache the current feature's info for download links
			if (issueType == FeatureIssueInfo::IssueType::VERSION_MISMATCH) {
				Feature* featureObj = s_featureLookupCache.FindFeature(shortName);
				if (featureObj) {
					issue.replacementFeatureDisplayName = featureObj->GetName();
					issue.replacementFeatureInstalled = false;  // Not installed (wrong version)
					issue.replacementFeatureModLink = featureObj->IsCore() ? "" : featureObj->GetFeatureModLink();
				} else {
					issue.replacementFeatureDisplayName = shortName;  // Fallback to short name
					issue.replacementFeatureInstalled = false;
					issue.replacementFeatureModLink = "";
				}
			}
			// For unknown features and obsolete without replacement, leave replacement fields empty
		}

		// Check for duplicates before adding
		auto existingIssue = std::find_if(s_featureIssues.begin(), s_featureIssues.end(),
			[&shortName](const FeatureIssueInfo& existing) {
				return existing.shortName == shortName;
			});

		if (existingIssue != s_featureIssues.end()) {
			// Update existing issue with new information if this one has more details
			if (issueType == FeatureIssueInfo::IssueType::OBSOLETE &&
				existingIssue->issueType == FeatureIssueInfo::IssueType::UNKNOWN) {
				// Upgrade unknown to obsolete with full details
				*existingIssue = issue;
				logger::debug("Updated existing unknown issue to obsolete for feature: {}", shortName);
			} else {
				logger::debug("Skipping duplicate feature issue for: {}", shortName);
			}
			return;
		}

		s_featureIssues.push_back(issue);
	}
	bool DeleteFeatureFiles(const FeatureIssueInfo& issue)
	{
		bool allSuccessful = true;
		std::vector<std::string> deletedFiles;
		std::vector<std::string> failedFiles;

		// Delete INI file
		if (issue.fileInfo.hasINI) {
			auto result = Util::FileHelpers::SafeDelete(issue.fileInfo.iniPath, "INI file");
			if (result.success) {
				deletedFiles.push_back(result.deletedDescription);
			} else {
				failedFiles.push_back(result.deletedDescription + " (" + result.errorMessage + ")");
				allSuccessful = false;
			}
		}

		// Delete deployed shader directory
		if (issue.fileInfo.hasDeployedFolder) {
			auto result = Util::FileHelpers::SafeDelete(issue.fileInfo.deployedFolderPath, "Shader directory");
			if (result.success) {
				deletedFiles.push_back(result.deletedDescription);
			} else {
				failedFiles.push_back(result.deletedDescription + " (" + result.errorMessage + ")");
				allSuccessful = false;
			}
		}

		// Log summary
		if (!deletedFiles.empty()) {
			logger::info("Successfully deleted {} file(s) for feature '{}':", deletedFiles.size(), issue.shortName);
			for (const auto& file : deletedFiles) {
				logger::info("  - {}", file);
			}
		}

		if (!failedFiles.empty()) {
			logger::error("Failed to delete {} file(s) for feature '{}':", failedFiles.size(), issue.shortName);
			for (const auto& file : failedFiles) {
				logger::error("  - {}", file);
			}
		}

		return allSuccessful;
	}

	void DrawFeatureIssuesUI()
	{
		if (!s_pendingIssueRemoval.empty()) {
			std::erase_if(s_featureIssues, [](const FeatureIssueInfo& i) { return i.shortName == s_pendingIssueRemoval; });
			s_pendingIssueRemoval.clear();
		}

		// Get theme colors from Menu system
		const auto menu = Menu::GetSingleton();
		const auto& theme = menu->GetTheme();

		const auto& featureIssues = GetFeatureIssues();

		if (featureIssues.empty()) {
			ImGui::TextWrapped("%s", T("menu.issues.no_issues", "No feature issues found!"));
			ImGui::TextWrapped("%s", T("menu.issues.all_ini_loading", "All feature INI files are loading successfully."));
			return;
		}

		// Separate issues by type for better organization
		std::vector<const FeatureIssueInfo*> shaderBreakingIssues;
		std::vector<const FeatureIssueInfo*> unknownIssues;
		std::vector<const FeatureIssueInfo*> obsoleteIssues;
		std::vector<const FeatureIssueInfo*> versionIssues;
		std::vector<const FeatureIssueInfo*> baselineIssues;

		for (const auto& issue : featureIssues) {
			if (issue.IsObsolete() && issue.ModifiedShaderDirectory()) {
				// Obsolete shader-modifying features are compilation breaking
				shaderBreakingIssues.push_back(&issue);
			} else if (issue.IsUnknown()) {
				// Unknown features are potentially compilation breaking but separate
				unknownIssues.push_back(&issue);
			} else if (issue.IsObsolete()) {
				obsoleteIssues.push_back(&issue);
			} else if (issue.IsVersionMismatch()) {
				versionIssues.push_back(&issue);
			} else if (issue.IsBaselineFailed()) {
				baselineIssues.push_back(&issue);
			}
		}
		// The issue sections on the left, the cleanup actions in a card on the right
		const ImGuiStyle& style = ImGui::GetStyle();
		const std::filesystem::path logPath = Util::PathHelpers::GetLogPath();
		const char* featuresLabel = T("menu.issues.open_features_folder", "Open Features Folder");
		const char* shadersLabel = T("menu.issues.open_shaders_directory", "Open Shaders Directory");
		const char* logsLabel = T("menu.issues.open_logs", "Open Logs");
		const char* clearLabel = T("menu.issues.clear_issue_list", "Clear Issue List");
		const float actionsWidth = std::max({ Util::MeasureLabeledButton(Icons::TI(MenuIcons::kFolder), featuresLabel),
									   Util::MeasureLabeledButton(Icons::TI(MenuIcons::kFolder), shadersLabel),
									   Util::MeasureLabeledButton(Icons::TI(MenuIcons::kLogs), logsLabel),
									   Util::MeasureLabeledButton(Icons::TI(ICON_TI_TRASH), clearLabel) }) +
		                           style.WindowPadding.x * 2.0f;
		if (!ImGui::BeginTable("##FeatureIssuesLayout", 2, ImGuiTableFlags_SizingStretchProp))
			return;
		ImGui::TableSetupColumn("##Issues", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn("##Actions", ImGuiTableColumnFlags_WidthFixed, actionsWidth);
		ImGui::TableNextColumn();

		// Most critical first
		struct IssueSection
		{
			const char* title;
			const char* description;
			const ImVec4& color;
			const std::vector<const FeatureIssueInfo*>& issues;
		};
		const IssueSection sections[] = {
			{ T("menu.issues.compilation_breaking_header", "Compilation Breaking Features"),
				T("menu.issues.compilation_breaking_desc",
					"The following features modified core shader files and must be completely uninstalled via your mod manager. "
					"Deleting just the INI file will not fix compilation errors if core shaders were modified."),
				theme.StatusPalette.Error, shaderBreakingIssues },
			{ T("menu.issues.unknown_features_header", "Unknown Features"),
				T("menu.issues.unknown_features_desc", "This version doesn't recognize these features. Remove them, as they can stop shaders from compiling."),
				theme.StatusPalette.Error, unknownIssues },
			{ T("menu.issues.obsolete_features_header", "Obsolete Features"),
				T("menu.issues.obsolete_features_desc", "These features are no longer needed and are turned off. You can safely remove them."),
				theme.StatusPalette.Warning, obsoleteIssues },
			{ T("menu.issues.wrong_version_header", "Wrong Version"),
				T("menu.issues.wrong_version_desc", "These features don't match this version and are turned off. Update them."),
				theme.StatusPalette.Warning, versionIssues },
			{ T("menu.issues.baseline_failures_header", "Broken Preset Files"),
				T("menu.issues.baseline_failures_desc", "These preset files couldn't be loaded. Update or reinstall the preset."),
				theme.StatusPalette.Error, baselineIssues },
		};
		// Each section stacks its title, description and features, with a rule between sections
		bool firstShown = true;
		for (const auto& section : sections) {
			if (section.issues.empty())
				continue;
			if (!std::exchange(firstShown, false))
				ImGui::Separator();
			ImGui::PushID(section.title);
			ImGui::TextColored(section.color, "%s", section.title);
			Util::Text::WrappedSecondary("%s", section.description);
			for (const auto* issue : section.issues)
				DrawFeatureIssue(*issue, section.color);
			ImGui::PopID();
		}

		// Cleanup actions, one per row at the card's width
		ImGui::TableNextColumn();
		if (BrowserUI::BeginCard("##CleanupActions", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY)) {
			const ImVec2 buttonSize(ImGui::GetContentRegionAvail().x, 0.0f);
			const auto openPath = [](const std::filesystem::path& path) { ShellExecuteA(NULL, "open", path.string().c_str(), NULL, NULL, SW_SHOWNORMAL); };
			if (Util::LabeledButton("##OpenFeatures", Icons::TI(MenuIcons::kFolder), featuresLabel, buttonSize))
				openPath(Util::PathHelpers::GetFeaturesRealPath());
			Util::HoverTip(T("menu.issues.open_features_folder_tooltip", "Opens the Features folder containing INI files for manual review."));
			if (Util::LabeledButton("##OpenShaders", Icons::TI(MenuIcons::kFolder), shadersLabel, buttonSize))
				openPath(Util::PathHelpers::GetShadersRealPath());
			Util::HoverTip(T("menu.issues.open_shaders_tooltip", "Opens the main Shaders directory to view individual feature shader folders."));
			if (!logPath.empty()) {
				if (Util::LabeledButton("##OpenLogs", Icons::TI(MenuIcons::kLogs), logsLabel, buttonSize))
					openPath(logPath);
				Util::HoverTip(T("menu.issues.open_logs_tooltip", "Opens the CommunityShaders.log file for manual review."));
			}
			if (Util::LabeledButton("##ClearIssues", Icons::TI(ICON_TI_TRASH), clearLabel, buttonSize))
				ClearFeatureIssues();
			Util::HoverTip(T("menu.issues.clear_issue_list_tooltip", "Clears this issue list (useful after cleanup)."));
		}
		ImGui::EndChild();
		ImGui::EndTable();
	}

	std::string GetCleanupGuide()
	{
		return std::format("{}\n- {}\n- {}\n- {}\n- {}", T("menu.issues.general_actions", "General Actions:"),
			T("menu.issues.use_open_features_folder", "Use 'Open Features Folder' to manually review INI files"),
			T("menu.issues.use_open_shaders_directory", "Use 'Open Shaders Directory' to check for orphaned shader folders"),
			T("menu.issues.use_open_logs", "Use 'Open Logs' to manually review the logs"),
			T("menu.issues.use_clear_issue_list", "Use 'Clear Issue List' to refresh after manual cleanup"));
	}

	/**
	 * @brief Puts the next piece of an issue row on the current line when it still fits the column, else starts it on
	 * a new line at the row's text indent, so a long row wraps instead of running past the column.
	 * @param a_width Width of the next piece.
	 * @param a_wrapX Screen x a wrapped line starts at (the feature name's left edge).
	 */
	static void SameLineOrWrap(float a_width, float a_wrapX)
	{
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		const float lineEnd = ImGui::GetItemRectMax().x;
		// Right after an item the cursor sits at the next line's start, so this is the column's right edge
		const float rightEdge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		if (lineEnd + spacing + a_width <= rightEdge) {
			ImGui::SameLine(0.0f, spacing);
			return;
		}
		ImGui::SetCursorScreenPos(ImVec2(a_wrapX, ImGui::GetCursorScreenPos().y));
		ImGui::AlignTextToFramePadding();
	}

	/** @brief Width of an ImGui::SmallButton with this label. */
	static float SmallButtonWidth(const char* a_label)
	{
		return ImGui::CalcTextSize(a_label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
	}

	static void DrawFeatureIssue(const FeatureIssueInfo& issue, const ImVec4& color)
	{
		// Get theme colors directly
		auto menu = Menu::GetSingleton();
		const auto& theme = menu->GetTheme();

		ImGui::PushID(issue.shortName.c_str());

		// Show feature name with appropriate color, on the same line height as the row's buttons
		ImGui::AlignTextToFramePadding();
		ImGui::Bullet();
		ImGui::SameLine();
		ImGui::TextColored(color, "%s",
			T(("menu.issues.feature_name." + issue.shortName).c_str(),
				issue.displayName.empty() ? issue.shortName.c_str() : issue.displayName.c_str()));
		const float wrapX = ImGui::GetItemRectMin().x;

		// Show detailed information in tooltip
		if (auto _tt = Util::HoverTooltipWrapper()) {
			// Show compilation failure warning at the top in red if applicable
			if ((issue.IsObsolete() && issue.ModifiedShaderDirectory()) || issue.IsUnknown()) {
				ImGui::TextColored(color, "%s", T("menu.issues.potential_compilation_failure", "POTENTIAL COMPILATION FAILURE"));
				if (issue.IsUnknown()) {
					ImGui::TextWrapped("%s", T("menu.issues.unknown_compilation_warning",
												 "This unknown feature may have modified core shader files and could be causing compilation failures. Unknown features should be removed if failures continue."));
				} else {
					ImGui::TextWrapped("%s", T("menu.issues.obsolete_compilation_failure",
												 "This old feature changed core shader files. Uninstall it in your mod manager."));
				}
				ImGui::Spacing();
				ImGui::Separator();
				ImGui::Spacing();
			}

			if (!issue.iniPath.empty()) {
				ImGui::TextWrapped(T("menu.issues.ini_path", "INI Path: %s"), issue.iniPath.c_str());
				ImGui::Spacing();
			}
			if (!issue.version.empty()) {
				ImGui::TextWrapped(T("menu.issues.current_version", "Current Version: %s"), issue.version.c_str());
				ImGui::Spacing();
			}
			if (issue.IsVersionMismatch() && !issue.minimumVersionRequired.empty()) {
				ImGui::TextWrapped(T("menu.issues.minimum_required", "Minimum Required: %s"), issue.minimumVersionRequired.c_str());
				ImGui::Spacing();
			}
			ImGui::TextWrapped(T("menu.issues.issue_label", "Issue: %s"), issue.rejectionReason.c_str());

			if (issue.IsObsolete() && !issue.replacementFeature.empty()) {
				ImGui::Spacing();
				ImGui::TextWrapped(T("menu.issues.replacement_label", "Replacement: %s"), issue.replacementFeatureDisplayName.c_str());
			}

			if (issue.IsObsolete() && !issue.userMessage.empty()) {
				ImGui::Spacing();
				ImGui::TextWrapped(T("menu.issues.guidance_label", "Guidance: %s"), issue.userMessage.c_str());
			}

			// Show file information
			if (issue.fileInfo.hasINI || issue.fileInfo.hasDeployedFolder) {
				ImGui::Spacing();
				ImGui::Separator();
				ImGui::TextColored(theme.Palette.Text, "%s", T("menu.issues.files_label", "Files:"));

				if (issue.fileInfo.hasINI) {
					ImGui::TextWrapped(T("menu.issues.ini_label", "INI: %s"), issue.fileInfo.iniPath.c_str());
				}
				if (issue.fileInfo.hasDeployedFolder) {
					ImGui::TextWrapped(T("menu.issues.shader_folder", "Shader Folder: %s"), issue.fileInfo.deployedFolderPath.c_str());
					if (!issue.fileInfo.hlslFiles.empty()) {
						ImGui::TextWrapped(T("menu.issues.hlsl_files_found", "HLSL Files: %zu found"), issue.fileInfo.hlslFiles.size());
					}
				}

				// Show timestamp information
				if (!issue.fileInfo.timestampDisplay.empty()) {
					ImGui::Spacing();
					ImGui::TextColored(theme.Palette.Text, "%s", T("menu.issues.last_modified", "Last Modified:"));
					ImGui::TextWrapped(T("menu.issues.time_label", "Time: %s"), issue.fileInfo.timestampDisplay.c_str());
					if (!issue.fileInfo.latestTimestampFile.empty()) {
						ImGui::TextWrapped(T("menu.issues.file_label", "File: %s"), issue.fileInfo.latestTimestampFile.c_str());
					}
				}
			}
		}

		// Handle replacement feature actions for obsolete features
		if (issue.IsObsolete() && !issue.replacementFeature.empty()) {
			// Show replacement info using friendly name with emphasis; the three parts wrap as one
			const char* replacedPrefix = T("menu.issues.replaced_by_prefix", "(replaced by ");
			const char* replacedSuffix = T("menu.issues.replaced_by_suffix", ")");
			SameLineOrWrap(ImGui::CalcTextSize(replacedPrefix).x + ImGui::CalcTextSize(issue.replacementFeatureDisplayName.c_str()).x +
							   ImGui::CalcTextSize(replacedSuffix).x,
				wrapX);
			ImGui::Text("%s", replacedPrefix);
			ImGui::SameLine(0, 0);  // No spacing
			ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", issue.replacementFeatureDisplayName.c_str());
			ImGui::SameLine(0, 0);  // No spacing
			ImGui::Text("%s", replacedSuffix);

			if (issue.replacementFeatureInstalled) {
				// Show "Open" button to navigate to the replacement feature
				{
					auto openKey = "menu.issues.open_feature_settings";
					auto openDefault = "Open " + issue.replacementFeatureDisplayName + " Settings";
					auto openText = I18n::GetSingleton()->Format(openKey, { { "name", issue.replacementFeatureDisplayName } }, openDefault.c_str());
					SameLineOrWrap(SmallButtonWidth(openText.c_str()), wrapX);
					if (ImGui::SmallButton(openText.c_str())) {
						// Navigate to the replacement feature in the menu
						menu->SelectFeatureMenu(issue.replacementFeature);
						logger::debug("User requested to open {} feature menu", issue.replacementFeature);
					}
				}

				if (auto _tt = Util::HoverTooltipWrapper()) {
					auto tipKey = "menu.issues.open_settings_tooltip";
					auto tipDefault = "Open the installed " + issue.replacementFeatureDisplayName + " feature settings";
					auto tipText = I18n::GetSingleton()->Format(tipKey, { { "name", issue.replacementFeatureDisplayName } }, tipDefault.c_str());
					ImGui::Text("%s", tipText.c_str());
				}
			} else {
				// Check if replacement feature has a download link (cached)
				if (!issue.replacementFeatureModLink.empty()) {
					{
						auto dlKey = "menu.issues.download_button";
						auto dlDefault = "Download " + issue.replacementFeatureDisplayName;
						auto dlText = I18n::GetSingleton()->Format(dlKey, { { "name", issue.replacementFeatureDisplayName } }, dlDefault.c_str());
						SameLineOrWrap(SmallButtonWidth(dlText.c_str()), wrapX);
						if (ImGui::SmallButton(dlText.c_str())) {
							ShellExecuteA(0, 0, issue.replacementFeatureModLink.c_str(), 0, 0, SW_SHOW);
						}
					}

					if (auto _tt = Util::HoverTooltipWrapper()) {
						auto tipKey = "menu.issues.download_replacement_tooltip";
						auto tipDefault = "Download the replacement feature: " + issue.replacementFeatureDisplayName;
						auto tipText = I18n::GetSingleton()->Format(tipKey, { { "name", issue.replacementFeatureDisplayName } }, tipDefault.c_str());
						ImGui::Text("%s", tipText.c_str());
					}
				}
			}
		}

		// Handle download action for version mismatch features
		if (IsVersionMismatchForCoreFeature(issue)) {
			const char* coreInstalled = T("menu.issues.core_feature_installed", "Core feature already installed");
			SameLineOrWrap(ImGui::CalcTextSize(coreInstalled).x, wrapX);
			ImGui::Text("%s", coreInstalled);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextWrapped("%s", T("menu.issues.core_feature_installed_tooltip",
											 "This feature is already included as part of the core Community Shaders installation. Uninstall this feature with your mod manager."));
			}
		} else if (issue.IsVersionMismatch()) {
			if (!issue.replacementFeatureModLink.empty()) {
				std::string buttonKey;
				std::string buttonDefault;
				if (issue.minimumVersionRequired.empty()) {
					buttonKey = "menu.issues.download_latest_button";
					buttonDefault = "Download Latest " + issue.replacementFeatureDisplayName;
				} else {
					buttonKey = "menu.issues.download_version_button";
					buttonDefault = "Download " + issue.replacementFeatureDisplayName + " " + issue.minimumVersionRequired + "+";
				}
				auto buttonText = I18n::GetSingleton()->Format(buttonKey,
					{ { "name", issue.replacementFeatureDisplayName }, { "version", issue.minimumVersionRequired } },
					buttonDefault.c_str());

				SameLineOrWrap(SmallButtonWidth(buttonText.c_str()), wrapX);
				if (ImGui::SmallButton(buttonText.c_str())) {
					ShellExecuteA(0, 0, issue.replacementFeatureModLink.c_str(), 0, 0, SW_SHOW);
				}

				if (auto _tt = Util::HoverTooltipWrapper()) {
					if (!issue.minimumVersionRequired.empty()) {
						auto tipText = I18n::GetSingleton()->Format("menu.issues.download_version_tooltip",
							{ { "name", issue.replacementFeatureDisplayName }, { "version", issue.minimumVersionRequired } },
							"Download {name} version {version} or later");
						ImGui::Text("%s", tipText.c_str());
					} else {
						auto tipText = I18n::GetSingleton()->Format("menu.issues.download_latest_tooltip",
							{ { "name", issue.replacementFeatureDisplayName } },
							("Download the latest version of " + issue.replacementFeatureDisplayName).c_str());
						ImGui::Text("%s", tipText.c_str());
					}
				}
			} else {
				// Show message when no download link is available
				if (issue.minimumVersionRequired.empty()) {
					const char* updateText = T("menu.issues.update_required", "Update Required");
					SameLineOrWrap(ImGui::CalcTextSize(updateText).x, wrapX);
					ImGui::TextWrapped("%s", updateText);
				} else {
					auto updateText = I18n::GetSingleton()->Format("menu.issues.update_to_version_required",
						{ { "version", issue.minimumVersionRequired } },
						"Update to {version}+ Required");
					SameLineOrWrap(ImGui::CalcTextSize(updateText.c_str()).x, wrapX);
					ImGui::TextWrapped("%s", updateText.c_str());
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					if (!issue.minimumVersionRequired.empty()) {
						auto tipText = I18n::GetSingleton()->Format("menu.issues.update_version_required_tooltip",
							{ { "version", issue.minimumVersionRequired } },
							("This feature needs to be updated to version " + issue.minimumVersionRequired + " or later. Check the mod page manually.").c_str());
						ImGui::Text("%s", tipText.c_str());
					} else {
						ImGui::Text("%s", T("menu.issues.update_no_link_tooltip",
											  "This feature needs to be updated but no download link is available. Check the mod page manually."));
					}
				}
			}
		}

		// Show download button for any feature with a download link (even if no replacement)
		if (!issue.IsVersionMismatch() && !issue.IsObsolete() && !issue.replacementFeatureModLink.empty()) {
			{
				auto dlKey = "menu.issues.download_button";
				auto dlDefault = "Download " + issue.replacementFeatureDisplayName;
				auto dlText = I18n::GetSingleton()->Format(dlKey, { { "name", issue.replacementFeatureDisplayName } }, dlDefault.c_str());
				SameLineOrWrap(SmallButtonWidth(dlText.c_str()), wrapX);
				if (ImGui::SmallButton(dlText.c_str())) {
					ShellExecuteA(0, 0, issue.replacementFeatureModLink.c_str(), 0, 0, SW_SHOW);
				}
			}

			if (auto _tt = Util::HoverTooltipWrapper()) {
				auto tipText = I18n::GetSingleton()->Format("menu.issues.download_tooltip",
					{ { "name", issue.replacementFeatureDisplayName } },
					"Download {name}");
				ImGui::Text("%s", tipText.c_str());
			}
		}
		// Show delete button for:
		// 1. Features that don't modify shader directories (safe to delete)
		// 2. Obsolete features with replacements (user can install replacement after deletion)
		bool canSafelyDelete = (!issue.ModifiedShaderDirectory() || (issue.IsObsolete() && !issue.replacementFeature.empty())) && !IsVersionMismatchForCoreFeature(issue);
		// Without a file, Delete would only hide the row.
		canSafelyDelete &= !issue.IsBaselineFailed() || issue.fileInfo.hasINI;
		if (canSafelyDelete) {
			SameLineOrWrap(ImGui::GetFrameHeight(), wrapX);
			std::string confirmPopupId = "Confirm Delete##" + issue.shortName;
			const char* deleteTooltip = issue.IsUnknown() ?
			                                T("menu.issues.delete_unknown_tooltip",
												"Delete files for this unknown feature. WARNING: If this feature modified core shaders, deletion may not fix compilation issues.") :
			                                T("menu.issues.delete_files_tooltip", "Delete all files associated with this feature (INI, shaders, etc.)");
			if (Util::IconButton("##Delete", Icons::TI(ICON_TI_TRASH), deleteTooltip))
				ImGui::OpenPopup(confirmPopupId.c_str());

			// Confirmation popup for deletion
			if (auto popup = Util::CenteredPopupModal(confirmPopupId.c_str())) {
				ImGui::TextWrapped(T("menu.issues.delete_confirm",
									   "Are you sure? This will delete all files for feature '%s'?"),
					issue.displayName.empty() ? issue.shortName.c_str() : issue.displayName.c_str());
				ImGui::Spacing();

				// Enhanced warning for unknown features
				if (issue.IsUnknown()) {
					ImGui::TextColored(theme.StatusPalette.Error, "%s", T("menu.issues.warning_label", "WARNING:"));
					ImGui::TextWrapped("%s", T("menu.issues.unknown_delete_warning",
												 "This is an UNKNOWN feature. If it modified core shader files (outside of its own folder), deleting these files alone will NOT fix shader compilation issues."));
					ImGui::Spacing();
					ImGui::TextColored(theme.StatusPalette.Warning, "%s", T("menu.issues.compilation_persist_warning", "If compilation issues persist after deletion:"));
					ImGui::BulletText("%s", T("menu.issues.uninstall_via_mod_manager", "Completely uninstall the feature via your mod manager"));
					ImGui::BulletText("%s", T("menu.issues.check_modified_files", "Check for modified files in Data/Shaders/ (not in feature subfolders)"));
					ImGui::BulletText("%s", T("menu.issues.reinstall_cs", "Consider reinstalling Community Shaders if issues persist"));
					ImGui::Spacing();
					ImGui::Separator();
					ImGui::Spacing();
				}

				ImGui::TextColored(theme.StatusPalette.Warning, "%s", T("menu.issues.this_will_delete", "This will delete:"));
				if (issue.fileInfo.hasINI) {
					ImGui::BulletText(T("menu.issues.ini_file_label", "INI file: %s"), issue.fileInfo.iniPath.c_str());
				}
				if (issue.fileInfo.hasDeployedFolder) {
					ImGui::BulletText(T("menu.issues.shader_directory_label", "Shader directory: %s"), issue.fileInfo.deployedFolderPath.c_str());
					if (!issue.fileInfo.hlslFiles.empty()) {
						ImGui::BulletText(T("menu.issues.hlsl_files_count", "%zu HLSL files"), issue.fileInfo.hlslFiles.size());
					}
				}

				ImGui::Spacing();
				ImGui::TextColored(theme.StatusPalette.Error, "%s", T("menu.issues.cannot_be_undone", "This action cannot be undone!"));
				ImGui::Spacing();

				if (Util::Button(T("menu.issues.delete", "Delete"), ImVec2(120, 0))) {
					if (DeleteFeatureFiles(issue)) {
						s_pendingIssueRemoval = issue.shortName;
					}
					ImGui::CloseCurrentPopup();
				}
				ImGui::SetItemDefaultFocus();
				ImGui::SameLine();
				if (Util::Button(T("menu.issues.cancel", "Cancel"), ImVec2(120, 0))) {
					ImGui::CloseCurrentPopup();
				}
			}
		}
		if (issue.IsBaselineFailed()) {
			ImGui::Indent();
			ImGui::TextWrapped("%s", issue.rejectionReason.c_str());
			ImGui::Unindent();
		}
		ImGui::PopID();
	}

	static bool IsVersionMismatchForCoreFeature(const FeatureIssueInfo& issue)
	{
		if (!issue.IsVersionMismatch())
			return false;
		Feature* f = s_featureLookupCache.FindFeature(issue.shortName);
		return f && f->IsCore();
	}

	bool IsReplacementFeatureInstalled(const std::string& featureName)
	{
		Feature* feature = s_featureLookupCache.FindFeature(featureName);
		return feature ? feature->loaded : false;
	}

	std::string FeatureIssues::GetFeatureModLink(const std::string& featureName)
	{
		Feature* feature = s_featureLookupCache.FindFeature(featureName);
		if (feature && !feature->IsCore()) {
			return feature->GetFeatureModLink();
		}
		return "";
	}

	bool IsObsoleteFeature(const std::string& featureName)
	{
		// Check if the feature is in our obsolete features map
		return s_obsoleteFeatureData.find(featureName) != s_obsoleteFeatureData.end();
	}

	std::string GetReplacement(const std::string& featureName)
	{
		const auto it = s_obsoleteFeatureData.find(featureName);
		return it != s_obsoleteFeatureData.end() && !it->second.replacementFeature.empty() ? it->second.replacementFeature : featureName;
	}

	void ScanForOrphanedFeatureINIs(bool checkLoadedFeatures)
	{
		std::filesystem::path featuresPath = Util::PathHelpers::GetFeaturesPath();

		if (!std::filesystem::exists(featuresPath)) {
			return;
		}

		// Get list of active feature names
		std::set<std::string> activeFeatureNames;
		const auto& features = Feature::GetFeatureList();
		for (auto* feature : features) {
			activeFeatureNames.insert(feature->GetShortName());
		}

		// If requested, check loaded features for issues (e.g., features that failed to load)
		if (checkLoadedFeatures) {
			for (auto* feature : features) {
				// Re-add issues for features that were not successfully loaded
				if (!feature->loaded && !feature->failedLoadedMessage.empty()) {
					FeatureFileInfo fileInfo = GetFeatureFileInfo(feature->GetShortName());
					// For features that failed to load, we'll assume version mismatch as the most common cause
					// The original error message and details were already constructed during initial loading
					AddFeatureIssue(feature->GetShortName(), feature->version, feature->failedLoadedMessage,
						FeatureIssueInfo::IssueType::VERSION_MISMATCH, fileInfo);
				}
			}
		}

		// Scan for INI files
		try {
			for (const auto& entry : std::filesystem::directory_iterator(featuresPath)) {
				if (entry.is_regular_file() && entry.path().extension() == ".ini") {
					std::string featureName = entry.path().stem().string();

					// Skip if this feature is in the active list (it will be processed normally)
					if (activeFeatureNames.find(featureName) != activeFeatureNames.end()) {
						continue;
					}

					// This is an orphaned INI file - check if it's a known obsolete feature
					if (IsObsoleteFeature(featureName)) {
						// Read version from INI file
						CSimpleIniA ini;
						ini.SetUnicode();
						ini.LoadFile(entry.path().c_str());

						std::string version = "unknown";
						if (auto value = ini.GetValue("Info", "Version")) {
							version = value;
						}

						FeatureFileInfo fileInfo = GetFeatureFileInfo(featureName);
						AddFeatureIssue(featureName, version,
							std::format("{} is an obsolete feature that has been removed", featureName),
							FeatureIssueInfo::IssueType::OBSOLETE, fileInfo);

						logger::warn("Found orphaned obsolete feature INI: {} version {}", featureName, version);
					} else {
						// Unknown orphaned feature
						FeatureFileInfo fileInfo = GetFeatureFileInfo(featureName);
						AddFeatureIssue(featureName, "unknown",
							std::format("{} is not recognized by this CS version", featureName),
							FeatureIssueInfo::IssueType::UNKNOWN, fileInfo);

						logger::warn("Found orphaned unknown feature INI: {}", featureName);
					}
				}
			}
		} catch (const std::filesystem::filesystem_error& e) {
			logger::warn("Error scanning Features directory: {}", e.what());
		}
	}
	// Developer mode test INI functionality
	namespace Test
	{
		// Static storage for tracking test INIs across session
		static std::vector<TestIniInfo> s_activeTestInis;

		// Path for persistent test state file
		static std::filesystem::path GetTestStateFilePath()
		{
			return Util::PathHelpers::GetFeaturesPath() / "CSDevTestState.test";
		}

		// TestIniInfo method implementations
		bool TestIniInfo::stillExists() const
		{
			return std::filesystem::exists(testIniPath);
		}

		bool TestIniInfo::wasManuallyDeleted() const
		{
			return !std::filesystem::exists(testIniPath);
		}

		bool LoadPersistentTestState()
		{
			const auto document = Util::FileHelpers::ReadJsonObject(GetTestStateFilePath(), "persistent test state");
			if (!document) {
				return false;
			}

			try {
				const auto& stateData = *document;
				s_activeTestInis.clear();
				if (stateData.contains("testInis") && stateData["testInis"].is_array()) {
					for (const auto& testData : stateData["testInis"]) {
						TestIniInfo testInfo;
						testInfo.testIniPath = testData.at("testIniPath").get<std::string>();
						testInfo.isNewFile = testData.at("isNewFile").get<bool>();
						testInfo.testType = testData.at("testType").get<std::string>();
						testInfo.featureName = testData.at("featureName").get<std::string>();
						testInfo.originalVersion = testData.at("originalVersion").get<std::string>();

						s_activeTestInis.push_back(testInfo);
					}
				}

				logger::debug("Loaded {} test INI records from persistent state", s_activeTestInis.size());
				return !s_activeTestInis.empty();
			} catch (const std::exception& e) {
				logger::warn("Failed to load persistent test state: {}", e.what());
				return false;
			}
		}
		bool SavePersistentTestState()
		{
			const auto stateFilePath = GetTestStateFilePath();

			try {
				nlohmann::json stateData;
				nlohmann::json testArray = nlohmann::json::array();

				for (const auto& testInfo : s_activeTestInis) {
					nlohmann::json testData;
					testData["testIniPath"] = testInfo.testIniPath;
					testData["isNewFile"] = testInfo.isNewFile;
					testData["testType"] = testInfo.testType;
					testData["featureName"] = testInfo.featureName;
					testData["originalVersion"] = testInfo.originalVersion;
					testArray.push_back(testData);
				}

				stateData["testInis"] = testArray;
				stateData["created"] = std::chrono::duration_cast<std::chrono::seconds>(
					std::chrono::system_clock::now().time_since_epoch())
				                           .count();

				if (!Util::FileHelpers::WriteJsonAtomically(stateFilePath, stateData, 2, "persistent test state")) {
					return false;
				}

				logger::debug("Saved {} test INI records to persistent state", s_activeTestInis.size());
				return true;
			} catch (const std::exception& e) {
				logger::warn("Failed to save persistent test state: {}", e.what());
				return false;
			}
		}

		std::string GetTestStateDescription()
		{
			// Always refresh from disk to get the most current state
			LoadPersistentTestState();

			if (s_activeTestInis.empty()) {
				return T("menu.issues.test.no_active_inis", "No test INI files are currently active.");
			}

			std::string description = I18n::GetSingleton()->Format("menu.issues.test.active_inis_count",
				{ { "count", std::to_string(s_activeTestInis.size()) } },
				"Active test INI files ({count}):\n");

			int activeCount = 0, deletedCount = 0, obsoleteCount = 0, unknownCount = 0, versionCount = 0;
			std::vector<std::string> obsoleteFeatures, unknownFeatures, versionFeatures, deletedFeatures;

			for (const auto& testInfo : s_activeTestInis) {
				bool exists = testInfo.stillExists();
				bool deleted = testInfo.wasManuallyDeleted();

				if (exists) {
					activeCount++;
				} else if (deleted) {
					deletedCount++;
					deletedFeatures.push_back(testInfo.featureName);
				}

				if (testInfo.testType.find("obsolete") != std::string::npos) {
					obsoleteCount++;
					obsoleteFeatures.push_back(testInfo.featureName + (deleted ? " (deleted)" : ""));
				} else if (testInfo.testType.find("unknown") != std::string::npos) {
					unknownCount++;
					unknownFeatures.push_back(testInfo.featureName + (deleted ? " (deleted)" : ""));
				} else if (testInfo.testType.find("version") != std::string::npos) {
					versionCount++;
					std::string versionInfo = testInfo.featureName;
					if (!testInfo.originalVersion.empty()) {
						versionInfo += " (was: " + testInfo.originalVersion + ")";
					}
					if (deleted) {
						versionInfo += " (deleted)";
					} else if (!testInfo.isNewFile) {
						versionInfo += " (modified)";
					}
					versionFeatures.push_back(versionInfo);
				}
			}

			// Helper function to join vector elements with commas
			auto joinWithCommas = [](const std::vector<std::string>& vec) -> std::string {
				std::string result;
				for (size_t i = 0; i < vec.size(); ++i) {
					if (i > 0)
						result += ", ";
					result += vec[i];
				}
				return result;
			};

			// Detailed breakdown by type
			if (obsoleteCount > 0) {
				description += I18n::GetSingleton()->Format("menu.issues.test.obsolete_breakdown",
					{ { "count", std::to_string(obsoleteCount) }, { "list", joinWithCommas(obsoleteFeatures) } },
					std::format("Obsolete features ({}): {}\n", obsoleteCount, joinWithCommas(obsoleteFeatures)).c_str());
			}

			if (unknownCount > 0) {
				description += I18n::GetSingleton()->Format("menu.issues.test.unknown_breakdown",
					{ { "count", std::to_string(unknownCount) }, { "list", joinWithCommas(unknownFeatures) } },
					std::format("Unknown features ({}): {}\n", unknownCount, joinWithCommas(unknownFeatures)).c_str());
			}

			if (versionCount > 0) {
				description += I18n::GetSingleton()->Format("menu.issues.test.version_breakdown",
					{ { "count", std::to_string(versionCount) }, { "list", joinWithCommas(versionFeatures) } },
					std::format("Version mismatch ({}): {}\n", versionCount, joinWithCommas(versionFeatures)).c_str());
			}

			if (deletedCount > 0) {
				description += I18n::GetSingleton()->Format("menu.issues.test.deleted_notice",
					{ { "count", std::to_string(deletedCount) } },
					std::format("\n {} test file(s) manually deleted - markers remain for cleanup", deletedCount).c_str());
			}

			if (activeCount < static_cast<int>(s_activeTestInis.size())) {
				description += T("menu.issues.test.modified_notice", "\nSome test files modified - restore recommended to clean up");
			}

			return description;
		}

		std::vector<TestIniInfo>& GetCurrentTestInis()
		{
			// Load persistent state if we haven't already
			if (s_activeTestInis.empty()) {
				LoadPersistentTestState();
			}
			return s_activeTestInis;
		}

		bool HasActiveTestInis()
		{
			// Load persistent state if we haven't already
			if (s_activeTestInis.empty()) {
				LoadPersistentTestState();
			}
			return !s_activeTestInis.empty();
		}

		std::vector<TestIniInfo> CreateTestInis()
		{
			std::vector<TestIniInfo> createdInis;
			const std::filesystem::path featuresPath = Util::PathHelpers::GetFeaturesPath();

			// Ensure Features directory exists
			if (!std::filesystem::create_directories(featuresPath) && !std::filesystem::exists(featuresPath)) {
				logger::error("Failed to create Features directory: {}", featuresPath.string());
				return createdInis;
			}

			logger::info("Creating comprehensive test INI files for feature issue testing...");

			// Get list of loaded features for analysis
			const auto& loadedFeatures = Feature::GetFeatureList();
			std::unordered_map<std::string, Feature*> loadedFeatureMap;
			for (auto* feature : loadedFeatures) {
				loadedFeatureMap[feature->GetShortName()] = feature;
			}
			// 1. Dynamically select optimal obsolete features to cover all test cases
			// We need to test all combinations: shader-breaking/non-shader-breaking × with/without replacement
			struct ObsoleteTestCase
			{
				std::string category;
				bool shaderBreaking;
				bool hasReplacement;
				std::string selectedFeature;
			};

			std::vector<ObsoleteTestCase> requiredTestCases = {
				{ "non-shader-breaking with replacement", false, true, "" },
				{ "non-shader-breaking without replacement", false, false, "" },
				{ "shader-breaking with replacement", true, true, "" },
				{ "shader-breaking without replacement", true, false, "" }
			};

			// Find the best obsolete feature for each test case
			for (auto& testCase : requiredTestCases) {
				for (const auto& [featureName, featureData] : s_obsoleteFeatureData) {
					bool matches = (featureData.modifiedShaderDirectory == testCase.shaderBreaking) &&
					               (!featureData.replacementFeature.empty() == testCase.hasReplacement);

					if (matches && testCase.selectedFeature.empty()) {
						testCase.selectedFeature = featureName;
						logger::debug("Selected {} for test case: {}", featureName, testCase.category);
						break;
					}
				}

				if (testCase.selectedFeature.empty()) {
					logger::warn("Could not find obsolete feature for test case: {}", testCase.category);
				}
			}
			// Create test INIs for selected features
			for (const auto& testCase : requiredTestCases) {
				if (testCase.selectedFeature.empty())
					continue;

				const std::filesystem::path iniPath = featuresPath / (testCase.selectedFeature + ".ini");

				// Skip if already exists to avoid overwriting real files
				if (std::filesystem::exists(iniPath)) {
					logger::warn("Skipping {} test INI creation - file already exists", testCase.selectedFeature);
					continue;
				}

				try {
					// Create test INI content
					std::string iniContent = std::format(
						"[Info]\n"
						"Version = 1-0-0\n"
						"\n"
						"[Settings]\n"
						"# Test INI created by CS Developer Mode for {}\n"
						"# This feature is obsolete and will trigger feature issue detection\n"
						"TestFeature = true\n",
						testCase.category);

					// Write the test INI file
					std::ofstream outFile(iniPath, std::ios::out | std::ios::trunc);
					if (!outFile) {
						throw std::runtime_error("Failed to open file for writing");
					}

					outFile << iniContent;
					outFile.close();

					if (outFile.fail()) {
						throw std::runtime_error("Failed to write file contents");
					}
					TestIniInfo testInfo;
					testInfo.testIniPath = iniPath.string();
					testInfo.isNewFile = true;
					testInfo.testType = "obsolete";
					testInfo.featureName = testCase.selectedFeature;
					createdInis.push_back(testInfo);

					logger::debug("Created {} test INI: {}", testCase.category, iniPath.string());
				} catch (const std::exception& e) {
					logger::warn("Failed to create test INI for {}: {}", testCase.selectedFeature, e.what());
				}
			}

			// 2. Create unknown feature test INI
			const std::string unknownFeature = "CSDevTestUnknownFeature";
			const std::filesystem::path unknownIniPath = featuresPath / (unknownFeature + ".ini");
			if (!std::filesystem::exists(unknownIniPath)) {
				try {
					std::string iniContent =
						"[Info]\n"
						"Version = 9-9-9\n"
						"\n"
						"[Settings]\n"
						"# Unknown test feature created by CS Developer Mode\n"
						"# This will trigger unknown feature issue detection\n"
						"UnknownSetting = true\n";

					std::ofstream outFile(unknownIniPath, std::ios::out | std::ios::trunc);
					if (!outFile) {
						throw std::runtime_error("Failed to open file for writing");
					}

					outFile << iniContent;
					outFile.close();

					if (outFile.fail()) {
						throw std::runtime_error("Failed to write file contents");
					}
					TestIniInfo testInfo;
					testInfo.testIniPath = unknownIniPath.string();
					testInfo.isNewFile = true;
					testInfo.testType = "unknown";
					testInfo.featureName = unknownFeature;
					createdInis.push_back(testInfo);

					logger::debug("Created unknown feature test INI: {}", unknownIniPath.string());
				} catch (const std::exception& e) {
					logger::warn("Failed to create unknown test INI for {}: {}", unknownFeature, e.what());
				}
			} else {
				logger::warn("Skipping {} test INI creation - file already exists", unknownFeature);
			}  // 3. Create version mismatch tests - prioritize unloaded features to avoid disruption
			struct VersionMismatchCandidate
			{
				std::string featureName;
				bool hasModLink;
				bool isLoaded;
				bool hasExistingINI;
				std::string reason;
				int priority;  // Lower = higher priority (safer)
			};

			std::vector<VersionMismatchCandidate> versionCandidates;

			// Analyze ALL features (loaded and unloaded) to find safe version mismatch candidates
			for (const auto& [featureName, feature] : loadedFeatureMap) {
				const std::filesystem::path iniPath = featuresPath / (featureName + ".ini");

				std::string modLink = GetFeatureModLink(featureName);
				bool hasModLink = !modLink.empty();
				bool isLoaded = feature->loaded;
				bool hasExistingINI = std::filesystem::exists(iniPath);

				VersionMismatchCandidate candidate;
				candidate.featureName = featureName;
				candidate.hasModLink = hasModLink;
				candidate.isLoaded = isLoaded;
				candidate.hasExistingINI = hasExistingINI;

				// Priority system: lower number = higher priority (safer)
				if (!isLoaded && !hasExistingINI && hasModLink) {
					candidate.priority = 1;
					candidate.reason = "unloaded feature with mod link (safest - create new INI)";
				} else if (!isLoaded && !hasExistingINI && !hasModLink) {
					candidate.priority = 2;
					candidate.reason = "unloaded feature without mod link (safe - create new INI)";
				} else if (!isLoaded && hasExistingINI && hasModLink) {
					candidate.priority = 3;
					candidate.reason = "unloaded feature with mod link (modify existing INI)";
				} else if (!isLoaded && hasExistingINI && !hasModLink) {
					candidate.priority = 4;
					candidate.reason = "unloaded feature without mod link (modify existing INI)";
				} else if (isLoaded && hasExistingINI && hasModLink) {
					candidate.priority = 5;
					candidate.reason = "loaded feature with mod link (user can redownload if needed)";
				} else if (isLoaded && hasExistingINI && !hasModLink) {
					candidate.priority = 6;
					candidate.reason = "loaded feature without mod link (risky - disrupts user setup)";
				} else {
					// Skip invalid combinations (loaded without INI, etc.)
					continue;
				}

				versionCandidates.push_back(candidate);
			}

			// Sort candidates: by priority (safer first), then by mod link availability, then by name
			std::sort(versionCandidates.begin(), versionCandidates.end(),
				[](const auto& a, const auto& b) {
					if (a.priority != b.priority)
						return a.priority < b.priority;
					if (a.hasModLink != b.hasModLink)
						return a.hasModLink > b.hasModLink;
					return a.featureName < b.featureName;
				});
			// Select best candidates for comprehensive testing
			std::string withModLinkFeature, withoutModLinkFeature;
			for (const auto& candidate : versionCandidates) {
				if (candidate.hasModLink && withModLinkFeature.empty()) {
					withModLinkFeature = candidate.featureName;
				} else if (!candidate.hasModLink && withoutModLinkFeature.empty()) {
					withoutModLinkFeature = candidate.featureName;
				}

				// Stop when we have both types (with and without mod links)
				if (!withModLinkFeature.empty() && !withoutModLinkFeature.empty()) {
					break;
				}
			}

			// Create version mismatch tests for comprehensive coverage
			std::vector<std::string> testFeatures;
			if (!withModLinkFeature.empty())
				testFeatures.push_back(withModLinkFeature);
			if (!withoutModLinkFeature.empty() && withoutModLinkFeature != withModLinkFeature)
				testFeatures.push_back(withoutModLinkFeature);

			// Fallback to first available candidate if we don't have both types
			if (testFeatures.empty() && !versionCandidates.empty()) {
				testFeatures.push_back(versionCandidates[0].featureName);
			}
			bool versionMismatchCreated = false;
			for (const auto& testFeatureName : testFeatures) {
				const std::filesystem::path iniPath = featuresPath / (testFeatureName + ".ini");

				// Find the candidate info for decision making
				auto candidateIt = std::find_if(versionCandidates.begin(), versionCandidates.end(),
					[&testFeatureName](const auto& c) { return c.featureName == testFeatureName; });

				if (candidateIt == versionCandidates.end()) {
					logger::warn("Could not find candidate info for {}, skipping", testFeatureName);
					continue;
				}

				const auto& candidate = *candidateIt;

				try {
					if (candidate.hasExistingINI) {
						// Modify existing INI file (safer for loaded features)
						CSimpleIniA ini;
						ini.SetUnicode();
						SI_Error result = ini.LoadFile(iniPath.c_str());
						if (result < 0) {
							throw std::runtime_error("Failed to load existing INI file");
						}

						// Get the original version (if any)
						std::string originalVersion = "none";
						if (auto value = ini.GetValue("Info", "Version")) {
							originalVersion = value;
						}

						// Set the incompatible version to trigger version mismatch
						ini.SetValue("Info", "Version", "0-0-1");

						// Save the modified INI file
						result = ini.SaveFile(iniPath.c_str());
						if (result < 0) {
							throw std::runtime_error("Failed to save modified INI file");
						}

						TestIniInfo testInfo;
						testInfo.testIniPath = iniPath.string();
						testInfo.isNewFile = false;
						testInfo.testType = "version mismatch";
						testInfo.featureName = testFeatureName;
						testInfo.originalVersion = originalVersion;
						createdInis.push_back(testInfo);

						logger::debug("Modified existing INI for version mismatch test: {} ({})", iniPath.string(), candidate.reason);
					} else {
						// Create new INI file with incompatible version (safest for unloaded features)
						std::string iniContent =
							"[Info]\n"
							"Version = 0-0-1\n"
							"\n"
							"[Settings]\n"
							"# Test INI created by CS Developer Mode for version mismatch testing\n"
							"# This version (0-0-1) is incompatible and will trigger version mismatch detection\n"
							"TestFeature = true\n";

						std::ofstream outFile(iniPath, std::ios::out | std::ios::trunc);
						if (!outFile) {
							throw std::runtime_error("Failed to open file for writing");
						}

						outFile << iniContent;
						outFile.close();

						if (outFile.fail()) {
							throw std::runtime_error("Failed to write file contents");
						}

						TestIniInfo testInfo;
						testInfo.testIniPath = iniPath.string();
						testInfo.isNewFile = true;
						testInfo.testType = "version mismatch";
						testInfo.featureName = testFeatureName;
						testInfo.originalVersion = "none";  // No original version for new files
						createdInis.push_back(testInfo);

						logger::debug("Created new INI for version mismatch test: {} ({})", iniPath.string(), candidate.reason);
					}

					versionMismatchCreated = true;
				} catch (const std::exception& e) {
					logger::warn("Failed to create version mismatch test for {}: {}", testFeatureName, e.what());
				}
			}

			if (!versionMismatchCreated) {
				logger::warn("Could not create version mismatch test - no suitable existing features found");
			}
			// Store the created test INIs for later cleanup and save to persistent state
			s_activeTestInis = createdInis;
			SavePersistentTestState();
			// Immediately scan for feature issues to detect the newly created test INIs
			// This allows the UI to show updated status without requiring a restart
			if (!createdInis.empty()) {
				ScanForOrphanedFeatureINIs();
			}
			// Log summary of what was created
			if (createdInis.empty()) {
				logger::warn("No test INI files were created - check for existing files or permission issues");
			} else {
				logger::info("Created {} test INI files covering all major feature issue test cases. Feature issues will be detected immediately.", createdInis.size());

				int obsoleteCount = 0, unknownCount = 0, versionMismatchCount = 0;
				for (const auto& testInfo : createdInis) {
					std::filesystem::path path(testInfo.testIniPath);
					std::string filename = path.filename().string();
					if (filename.find("ComplexParallax") != std::string::npos ||
						filename.find("WaterBlending") != std::string::npos ||
						filename.find("TerrainBlending") != std::string::npos) {
						obsoleteCount++;
					} else if (filename.find("CSDevTestUnknown") != std::string::npos) {
						unknownCount++;
					} else if (!testInfo.isNewFile) {
						versionMismatchCount++;
					}
				}

				logger::info("Test coverage: {} obsolete, {} unknown, {} version mismatch",
					obsoleteCount, unknownCount, versionMismatchCount);
			}

			return createdInis;
		}

		bool RestoreOriginalState(const std::vector<TestIniInfo>& testInis)
		{
			bool success = true;
			logger::info("Restoring original state by cleaning up test INI files...");

			for (const auto& testInfo : testInis) {
				try {
					if (testInfo.isNewFile) {
						// Remove the test INI file we created.
						std::error_code ec;  // Use the error_code overload to avoid exceptions for non-critical errors like the file not existing.
						if (const bool removed = std::filesystem::remove(testInfo.testIniPath, ec); ec) {
							logger::warn("Error while trying to delete {}: {}", testInfo.testIniPath, ec.message());
							success = false;
						} else if (removed) {
							// Successfully deleted.
							logger::debug("Deleted {}", testInfo.testIniPath);
						}  // If !removed and no error, the file didn't exist, which is fine.
					} else {
						// Restore original version using INI functions
						CSimpleIniA ini;
						ini.SetUnicode();
						SI_Error result = ini.LoadFile(testInfo.testIniPath.c_str());
						if (result >= 0) {
							// Restore the original version
							if (testInfo.originalVersion == "none") {
								// Remove the version key if it wasn't there originally
								ini.Delete("Info", "Version");
							} else {
								// Restore the original version
								ini.SetValue("Info", "Version", testInfo.originalVersion.c_str());
							}

							// Save the restored INI file
							result = ini.SaveFile(testInfo.testIniPath.c_str());
							if (result >= 0) {
								logger::debug("Restored original version in INI: {}", testInfo.testIniPath);
							} else {
								throw std::runtime_error("Failed to save restored INI file");
							}
						} else {
							throw std::runtime_error("Failed to load INI file for restoration");
						}
					}
				} catch (const std::exception& e) {
					logger::warn("Failed to restore INI {}: {}", testInfo.testIniPath, e.what());
					success = false;
				}
			}  // Clear the active test INIs tracking and remove persistent state
			s_activeTestInis.clear();
			const auto stateFilePath = GetTestStateFilePath();
			const auto& stateFilePathString = Util::WStringToString(stateFilePath);
			try {
				bool removed = std::filesystem::remove(stateFilePath);
				if (!removed) {
					logger::warn("Failed to delete file {}", stateFilePathString);
				} else {
					logger::debug("Deleted {}", stateFilePathString);
				}
			} catch (const std::exception& e) {
				logger::warn("Expected to delete {}, but ran into exception: {}", stateFilePathString, e.what());
			}
			// Clear existing feature issues and rescan to update UI immediately
			// This ensures the restored state is reflected without requiring a restart
			// Use checkLoadedFeatures=true to detect all issues including from loaded features
			ClearFeatureIssues();
			ScanForOrphanedFeatureINIs(true);

			if (success) {
				logger::info("Successfully restored original state. Feature issues updated.");
			} else {
				logger::warn("Some test INI cleanup operations failed.");
			}
			return success;
		}
		void DrawDeveloperModeTestingUI()
		{
			// Refresh test state from disk and update feature issues to ensure current status
			RefreshTestState();

			// Get theme settings from Menu
			auto* menu = Menu::GetSingleton();
			const auto& themeSettings = menu->GetTheme();

			{
				{
					auto sectionWrapper = Util::SectionWrapper(
						T("menu.issues.test.feature_issue_testing", "Feature Issue Testing"),
						T("menu.issues.test.feature_issue_testing_desc",
							"These tools create test INI files to trigger all known feature issue types for testing purposes."),
						themeSettings.Palette.Text);

					if (sectionWrapper) {
						const bool hasActiveTests = HasActiveTestInis();
						if (hasActiveTests) {  // Warning section using theme colors
							ImGui::PushStyleColor(ImGuiCol_Text, themeSettings.StatusPalette.RestartNeeded);
							ImGui::TextWrapped("%s", T("menu.issues.test.active_inis_warning",
														 "Test INI files are currently active. Restart CS to see feature issues."));
							ImGui::PopStyleColor();  // Show detailed test state information
							ImGui::Spacing();
							ImGui::PushStyleColor(ImGuiCol_Text, themeSettings.StatusPalette.RestartNeeded);
							ImGui::TextWrapped("%s", GetTestStateDescription().c_str());
							ImGui::PopStyleColor();
							ImGui::Spacing();
						}

						// Create Test INIs button
						{
							auto disableGuard = Util::DisableGuard(hasActiveTests);
							auto buttonStyle = Util::StyledButtonWrapper(
								themeSettings.Palette.FrameBorder,
								themeSettings.StatusPalette.RestartNeeded,
								themeSettings.StatusPalette.CurrentHotkey);

							if (Util::Button(T("menu.issues.test.create_test_inis", "Create Test Inis"), { -1, 0 })) {
								auto testInis = CreateTestInis();
								logger::info("Created {} test INI files for feature issue testing", testInis.size());
							}
						}

						if (auto _tt = Util::HoverTooltipWrapper()) {
							ImGui::Text("%s", T("menu.issues.test.create_test_inis_tooltip",
												  "Creates test INI files that trigger all known feature issue cases:\n"
												  "- Obsolete features (ComplexParallaxMaterials, TerrainBlending, etc.)\n"
												  "- Unknown features (fake non-existent features)\n"
												  "- Version mismatch (modifies existing feature version)\n"
												  "Restart CS after creating to see the issues in action."));
						}

						// Restore button
						{
							auto disableGuard = Util::DisableGuard(!hasActiveTests);
							auto buttonStyle = Util::StyledButtonWrapper(
								themeSettings.Palette.FrameBorder,
								themeSettings.StatusPalette.Error,
								themeSettings.StatusPalette.CurrentHotkey);

							if (Util::Button(T("menu.issues.test.restore", "Restore"), { -1, 0 })) {
								auto& testInis = GetCurrentTestInis();
								if (RestoreOriginalState(testInis)) {
									logger::info("Successfully restored original state");
								} else {
									logger::warn("Some restoration operations failed");
								}
							}
						}

						if (auto _tt = Util::HoverTooltipWrapper()) {
							ImGui::Text("%s", T("menu.issues.test.restore_tooltip",
												  "Removes all test INI files and restores any modified INI files to their original state.\n"
												  "This undoes all changes made by 'Create Test Inis'.\n"
												  "Restart CS after restoring to see normal operation."));
						}
					}
				}
			}
		}
		bool RefreshTestState()
		{
			// Load the latest test state from disk without triggering feature issue scan
			// The scan should only be triggered when actual changes occur (create/restore)
			bool stateLoaded = LoadPersistentTestState();

			if (stateLoaded) {
				logger::debug("Refreshed test state from disk");
			}

			return stateLoaded;
		}

	}  // namespace Test

}
