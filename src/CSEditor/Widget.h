
#pragma once

#include "FormEditSources.h"
#include "UndoHistory.h"
#include "Util.h"
#include "Utils/Form.h"
#include "Utils/GameThread.h"
#include <algorithm>
#include <array>
#include <string_view>

#include <initializer_list>
#include <list>
#include <optional>
#include <type_traits>
#include <vector>

namespace WidgetUI
{
	// Search bar / dropdown
	constexpr float kSearchBarWidth = 200.0f;
	constexpr float kSearchDropdownWidth = 300.0f;
	constexpr size_t kSearchDropdownMaxResults = 5;

	// Search-result highlight pulse
	constexpr float kHighlightDurationSeconds = 2.0f;
	constexpr float kHighlightMaxAlpha = 0.3f;
	constexpr ImVec4 kHighlightFrameBg = ImVec4(0.3f, 0.6f, 1.0f, 1.0f);
	constexpr ImVec4 kHighlightFrameBgHovered = ImVec4(0.4f, 0.7f, 1.0f, 1.0f);

	// Transparent icon button styling
	constexpr ImVec4 kIconButtonTransparent = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
	constexpr float kIconButtonHoverAlpha = 0.25f;

	// Title-bar action chips: how much a filled text action brightens on hover
	constexpr float kTextActionHoverBoost = 0.2f;

	// Category section header text (light teal-blue)
	constexpr ImVec4 kCategoryHeaderColor = ImVec4(0.7f, 0.9f, 1.0f, 1.0f);

	// Icon button spacing
	constexpr float kIconButtonSpacing = 4.0f;
	constexpr float kIconButtonSizeRatio = 0.85f;
}

class Widget
{
public:
	RE::TESForm* form = nullptr;

	/** @brief Virtual destructor. */
	virtual ~Widget() {};

	static constexpr std::string_view kWeatherFolderName = "Weathers";
	static constexpr std::string_view kLightingTemplateFolderName = "Lighting Templates";
	static constexpr std::string_view kImageSpaceFolderName = "ImageSpaces";
	static constexpr std::string_view kVolumetricLightingFolderName = "Volumetric Lighting";
	static constexpr std::string_view kPrecipitationFolderName = "Precipitation";
	static constexpr std::string_view kVisualEffectsFolderName = "Visual Effects";
	static constexpr std::string_view kCellLightingFolderName = "Cell Lighting";
	static constexpr std::string_view kLensFlareFolderName = "Lens Flares";
	static constexpr std::string_view kOtherEditorWidgetsFolderName = "Other Editor Widgets";

	static constexpr std::array kSaveFolderNames = {
		kWeatherFolderName,
		kLightingTemplateFolderName,
		kImageSpaceFolderName,
		kVolumetricLightingFolderName,
		kPrecipitationFolderName,
		kVisualEffectsFolderName,
		kCellLightingFolderName,
		kLensFlareFolderName,
		kOtherEditorWidgetsFolderName
	};

	/** @brief Get the cached editor ID for this widget's form, retrying if using a fallback. */
	virtual std::string GetEditorID() const
	{
		// If using a fallback ID, retry getting the real EditorID
		if (isFallbackEditorID && form) {
			if (auto editorID = Util::GetFormEditorID(form); !editorID.empty()) {
				cachedEditorID = editorID;
				isFallbackEditorID = false;
				return editorID;
			}
		}
		return cachedEditorID;
	}

	/** @brief True when the form has no editor ID and GetEditorID() returns the type-prefixed save key instead. */
	bool HasFallbackEditorID() const
	{
		GetEditorID();  // retries the real editor ID, clearing the flag once one exists
		return isFallbackEditorID;
	}

	/** @brief SPID-based key for file save/load operations (load-order-portable). */
	std::string GetSaveKey() const
	{
		return cachedSaveKey;
	}

	/** @brief Full path to this widget's save file. */
	std::string GetSaveFilePath() const;

	/** @brief Save folder and save key, the form's identity in user and pack form edit folders. */
	FormEditSources::FormKey GetFormKey() const { return { GetFolderName(), GetSaveKey() }; }

	/** @brief Get the form ID as an 8-character hex string. */
	virtual std::string GetFormID() const
	{
		if (!form)
			return "00000000";
		return std::format("{:08X}", form->GetFormID());
	}

	/** @brief Get the plugin filename that owns this form. */
	virtual std::string GetFilename() const
	{
		if (!form)
			return "Invalid";
		if (auto file = form->GetFile())
			return std::format("{}", file->GetFilename());
		return "Generated";
	}

	/** @brief Cache the editor ID and save key from the form for fast subsequent lookups. */
	void CacheFormData()
	{
		if (!form) {
			cachedEditorID = "Invalid";
			cachedSaveKey = "Invalid";
			isFallbackEditorID = false;
			return;
		}

		// Cache the SPID-based save key (always load-order-portable)
		cachedSaveKey = Util::GetFormFileKey(form);

		// Try to resolve EditorID via shared utility
		std::string editorId = Util::GetFormEditorID(form);
		if (!editorId.empty()) {
			cachedEditorID = editorId;
			isFallbackEditorID = false;
			return;
		}

		// Fallback: type prefix + SPID key
		const char* prefix = [&]() -> const char* {
			switch (form->GetFormType()) {
			case RE::FormType::ImageSpace:
				return "IS";
			case RE::FormType::VolumetricLighting:
				return "VL";
			case RE::FormType::ShaderParticleGeometryData:
				return "Particle";
			case RE::FormType::LensFlare:
				return "LensFlare";
			case RE::FormType::ReferenceEffect:
				return "VisualEffect";
			default:
				return "Form";
			}
		}();
		cachedEditorID = std::format("{}_{}", prefix, cachedSaveKey);
		isFallbackEditorID = true;
	}

	/** @brief Draw this widget's ImGui editing interface. Must be implemented by subclasses. */
	virtual void DrawWidget() = 0;

	/** @brief Type name for widget-type-level state sharing (window size, etc.). */
	virtual const char* GetWidgetTypeName() const = 0;

	/**
	 * @brief Call instead of SetupWidgetWindowDefaults + ImGui::Begin. Tracks per-type window size.
	 *
	 * Action-button flags are consumed by the floating custom header (via drawExtras) when they
	 * fit beside the title; otherwise DrawWidgetHeader falls back to an inline row. Docked windows
	 * skip the custom header and place actions in the native title bar from DrawWidgetHeader.
	 * When searchId is set, the search field is drawn in the title bar between the title and actions.
	 */
	bool BeginWidgetWindow(bool showApply = true, bool showSaveLoadRevert = false, bool showForceWeather = false, RE::TESWeather* weather = nullptr, const char* searchId = nullptr);

	/** @brief Queue focus for the next BeginWidgetWindow call (use instead of SetWindowFocus on a not-yet-drawn window). */
	void RequestFocus() { View().pendingFocus = true; }

	/** @brief Returns true if any of this widget's windows is open. */
	bool IsOpen() const
	{
		return std::ranges::any_of(views, &WidgetView::open);
	}

	/**
	 * @brief Opens the window being drawn (the main one outside drawing), or closes every window.
	 * @param state True to open, false to close.
	 */
	void SetOpen(bool state = true)
	{
		if (state)
			View().open = true;
		else
			for (auto& view : views)
				view.open = false;
	}

	/** @brief Opens one more window on this widget, cascaded from the one being drawn; all windows share the edited settings. */
	void OpenAnotherView();

	/** @brief Closes the window that last had focus, leaving the others open. */
	void CloseFocusedView();

	/** @brief Draws every open window of this widget, then drops the extra ones that were closed. */
	void DrawViews();

	/** @brief Title with unique ImGui ID ("EditorID###FormID") of the window being drawn, else the first open one; dotted while unsaved, numbered for extra windows. */
	std::string GetWindowTitle() const
	{
		const char* unsavedMark = HasUnsavedChanges() ? "\xE2\x80\xA2 " : "";
		const auto openView = std::ranges::find_if(views, &WidgetView::open);
		const int viewId = currentView ? currentView->id : (openView != views.end() ? openView->id : 0);
		if (viewId == 0)
			return std::format("{}{}###{}", unsavedMark, GetEditorID(), GetFormID());
		return std::format("{}{} ({})###{}_{}", unsavedMark, GetEditorID(), viewId + 1, GetFormID(), viewId);
	}

	/** @brief Save the widget's current settings to its JSON file on disk. */
	void Save();

	/**
	 * @brief Load this widget's settings from its JSON file on disk.
	 * @param showNotification If true, display a notification on successful load.
	 */
	void Load(bool showNotification = true);

	/** @brief As of the last read of the editor's files. */
	bool HasSavedFile() const;

	/** @brief Delete this widget's saved JSON file from disk. */
	virtual void Delete();

	/** @brief Colour and tooltip of the badge marking a form the active preset pack supplies. */
	struct PackBadge
	{
		ImVec4 color;
		std::string tooltip;
	};
	/** @brief The pack badge for this form, or nullopt when the active pack has no file for it. */
	std::optional<PackBadge> GetPackBadge() const;
	/** @brief Draws the pack badge on the current line; nothing when the active pack has no file for this form. */
	void DrawPackSourceBadge() const;

	/** @brief Load widget-specific settings from the internal JSON object. Must be implemented by subclasses. */
	virtual void LoadSettings() = 0;

	/** @brief Save widget-specific settings to the internal JSON object. Must be implemented by subclasses. */
	virtual void SaveSettings() = 0;

	/**
	 * @brief Applies a copy of the settings to the form through GameThread::Write. A queued apply does not hold the widget: whoever
	 * destroys one while the game runs sends it through the queue too (EditorWindow::OpenCellLighting).
	 */
	virtual void RequestApply() = 0;

	/** @brief Revert widget settings to the last loaded state. Default implementation calls LoadSettings. */
	virtual void RevertChanges() { LoadSettings(); }

	/** @brief Returns true if the widget has unsaved modifications relative to its saved file. */
	virtual bool HasUnsavedChanges() const { return false; }

	/** @brief The settings being edited, for undo; null for a widget with nothing to undo. */
	virtual UndoHistory::SnapshotPtr CaptureEdits() const { return nullptr; }

	/** @brief Puts back settings CaptureEdits returned, and applies them to the form. */
	virtual void RestoreEdits(const UndoHistory::Snapshot&) {}

	/**
	 * @brief Reinitialize a weather form to apply form references that are only read at load time. On the game thread (queued
	 * from elsewhere).
	 * @param weather The weather form to reinitialize.
	 */
	static void ForceWeatherReinit(RE::TESWeather* weather);

	/** @brief Reinitialize the current sky weather (use when the specific weather is unknown). */
	static void ForceCurrentWeatherReinit();

	/** @brief Override to suppress per-frame auto-apply and show a manual-apply warning in the header. */
	virtual bool RequiresManualApply() const { return false; }

	/**
	 * @brief Draw action buttons inside the native title bar (docked windows) or the floating
	 *        custom header row (when called from BeginWithCustomHeader's drawExtras).
	 *
	 * Returns false when there is no host row or the row is too narrow; the caller should then
	 * draw the actions inline beside the search bar.
	 * @param customHeaderRow True when drawing inside BeginWithCustomHeader's drawExtras callback.
	 * @param searchId When non-null, draws the search field centred between the title and actions.
	 */
	bool DrawTitleBarActions(bool showApply, bool showSaveLoadRevert, bool showForceWeather, RE::TESWeather* weather, bool customHeaderRow = false, const char* searchId = nullptr);

	/**
	 * @brief Draw the common widget header with search bar and action buttons.
	 *
	 * Action buttons and search are placed in the title/custom header when BeginWidgetWindow
	 * already drew them, or in the native title bar when docked; otherwise they sit inline.
	 * Flags must match the values passed to BeginWidgetWindow.
	 */
	void DrawWidgetHeader(const char* searchId, bool showApply = true, bool showSaveLoadRevert = false, bool showForceWeather = false, RE::TESWeather* weather = nullptr);

	int deleteConfirmationFrame = -1;

	// Unified search dropdown + tab navigation + highlight helpers.
	// Widgets supply searchable entries via CollectSearchableSettings(); DrawSearchDropdown()
	// renders the matches and updates navigation state on selection.
	struct SearchResult
	{
		std::string displayName;
		std::string tabName;    // empty if widget has no tabs
		std::string settingId;  // id used for highlight matching
	};

	/** @brief One window onto the widget: its open state, focus request and search are its own, the settings are shared. */
	struct WidgetView
	{
		/// 0 is the main window, which is kept while closed; extra windows take the lowest free number from 1.
		int id = 0;
		bool open = false;
		bool pendingFocus = false;
		/// Where an extra window first appears, cascaded from the window that opened it.
		std::optional<ImVec2> spawnPos;
		bool customHeaderActionsDrawn = false;
		bool titleBarSearchDrawn = false;

		std::string searchBuffer;
		// Cached dropdown position from DrawWidgetHeader so DrawSearchDropdown() can anchor below the search bar.
		ImVec2 searchDropdownAnchor{ 0.0f, 0.0f };
		ImVec2 searchInputMin{ 0.0f, 0.0f };
		ImVec2 searchInputMax{ 0.0f, 0.0f };
		bool dropdownVisible = false;

		// Navigation / highlight state shared by the search dropdown.
		std::vector<SearchResult> searchResults;
		std::string activeTabOverride;
		std::string highlightedSetting;
		std::string highlightedDisplaySetting;
		float highlightStartTime = 0.0f;
		bool scrollToHighlighted = false;
		bool navigatedFromSearch = false;

		// Cache the last query searchResults was built for, so per-frame work is skipped
		// while the buffer is unchanged.
		std::string searchResultsForQuery;
	};

	/** @brief Collect all searchable settings for the search dropdown. Override to provide entries. */
	virtual std::vector<SearchResult> CollectSearchableSettings() const { return {}; }

	/** @brief Render the search dropdown. Call immediately after DrawWidgetHeader(). */
	void DrawSearchDropdown();

	/**
	 * @brief Get tab flags for search-driven tab navigation.
	 *
	 * Returns ImGuiTabItemFlags_SetSelected if the given tab matches the pending
	 * navigation request, otherwise 0. Clears the override after the first tab is set.
	 * @param tabName The tab name to check against the pending navigation.
	 * @return ImGuiTabItemFlags_SetSelected or 0.
	 */
	int GetTabFlagsForOverride(const std::string& tabName);

	/**
	 * @brief Check if a setting matches the current search query.
	 *
	 * Returns true when no search is active, or when settingId appears in the
	 * current filtered results. Use DrawIfMatchesSearch() for simple controls.
	 * @param settingId The setting identifier to check.
	 * @return True if the setting should be visible.
	 */
	bool MatchesSearch(const std::string& settingId) const;

	/**
	 * @brief Check if any of the given setting IDs match the current search query.
	 * @param settingIds List of setting identifiers to check.
	 * @return True if any setting matches or no search is active.
	 */
	bool MatchesAnySearch(std::initializer_list<const char*> settingIds) const;

	/**
	 * @brief Draw a control only if its setting ID matches the current search.
	 * @tparam DrawFn Callable taking const char* settingId, returning bool.
	 * @param  settingId The setting identifier for search filtering.
	 * @param  draw      Drawing callback invoked with the setting ID.
	 * @return True if the control was drawn and returned true.
	 */
	template <class DrawFn>
	bool DrawIfMatchesSearch(const char* settingId, DrawFn draw)
	{
		return MatchesSearch(settingId) && draw(settingId);
	}

	/** @copydoc DrawIfMatchesSearch(const char*, DrawFn) */
	template <class DrawFn>
	bool DrawIfMatchesSearch(const std::string& settingId, DrawFn draw)
	{
		return MatchesSearch(settingId) && draw(settingId.c_str());
	}

	/**
	 * @brief Draw a section only if its setting ID matches the current search.
	 * @tparam DrawFn Callable taking const char* settingId, returning void.
	 * @param  settingId The setting identifier for search filtering.
	 * @param  draw      Drawing callback invoked with the setting ID.
	 */
	template <class DrawFn>
	void DrawSearchSectionIfMatches(const char* settingId, DrawFn draw)
	{
		if (MatchesSearch(settingId))
			draw(settingId);
	}

	/** @copydoc DrawSearchSectionIfMatches(const char*, DrawFn) */
	template <class DrawFn>
	void DrawSearchSectionIfMatches(const std::string& settingId, DrawFn draw)
	{
		if (MatchesSearch(settingId))
			draw(settingId.c_str());
	}

	/** @brief Returns true if a search is active or the user navigated from search, indicating sections should be expanded. */
	bool ShouldOpenSearchSection() const { return !View().searchBuffer.empty() || View().navigatedFromSearch; }

	/** @brief Applies the edits at once when they changed and the editor is set to apply changes as they are made. */
	void AutoApply(bool changed);

	/** @brief Default-open collapsing header, forced open while a search drives the view. @return Whether it is open. */
	bool SearchHeader(const char* label) const
	{
		if (ShouldOpenSearchSection())
			ImGui::SetNextItemOpen(true, ImGuiCond_Always);
		return ImGui::CollapsingHeader(label, ImGuiTreeNodeFlags_DefaultOpen);
	}

	/**
	 * @brief Check if the given setting is currently highlighted by search navigation.
	 * @param settingId The setting identifier to check.
	 * @return True if this setting is within the animated highlight window.
	 */
	bool IsHighlighted(const std::string& settingId) const;

	/**
	 * @brief Push a pulsing highlight style for the next ImGui widget. Call PopHighlightStyle after.
	 * @param settingId The setting identifier being highlighted.
	 */
	void PushHighlightStyle(const std::string& settingId);

	/**
	 * @brief Pop the highlight style pushed by PushHighlightStyle.
	 * @param settingId The setting identifier that was highlighted.
	 */
	void PopHighlightStyle(const std::string& settingId);

	/**
	 * @brief Push highlight style only if the setting is currently highlighted.
	 * @param settingId The setting identifier to check and potentially highlight.
	 * @return True if highlight was pushed (caller must call PopHighlightIfNeeded).
	 */
	bool PushHighlightIfNeeded(const std::string& settingId)
	{
		if (!IsHighlighted(settingId))
			return false;
		PushHighlightStyle(settingId);
		return true;
	}

	/**
	 * @brief Pop highlight style if it was previously pushed.
	 * @param settingId The setting identifier.
	 * @param pushed    The return value from the corresponding PushHighlightIfNeeded call.
	 */
	void PopHighlightIfNeeded(const std::string& settingId, bool pushed)
	{
		if (pushed)
			PopHighlightStyle(settingId);
	}

	/**
	 * @brief Draw a control wrapped with automatic highlight push/pop.
	 * @tparam DrawFn Callable returning void or a value.
	 * @param  settingId The setting identifier for highlight matching.
	 * @param  draw      Drawing callback to invoke between push and pop.
	 * @return The return value of draw, if non-void.
	 */
	template <class DrawFn>
	auto DrawWithHighlight(const std::string& settingId, DrawFn draw)
	{
		const bool highlighted = PushHighlightIfNeeded(settingId);
		if constexpr (std::is_void_v<std::invoke_result_t<DrawFn>>) {
			draw();
			PopHighlightIfNeeded(settingId, highlighted);
		} else {
			auto result = draw();
			PopHighlightIfNeeded(settingId, highlighted);
			return result;
		}
	}

	/**
	 * @brief Draw a modal confirmation dialog for deleting this widget's saved data.
	 * @param popupId ImGui popup ID for the modal.
	 */
	void DrawDeleteConfirmationModal(const char* popupId = "DeleteConfirmation");

	json js = json();

protected:
	mutable std::string cachedEditorID;
	mutable std::string cachedSaveKey;
	mutable bool isFallbackEditorID = false;
	virtual void DrawMenu();
	std::string GetFolderName() const;

	/** @brief The window being drawn, or the main window outside drawing. */
	WidgetView& View() { return currentView ? *currentView : views.front(); }
	const WidgetView& View() const { return currentView ? *currentView : views.front(); }

	/// A list so a window opened mid-draw leaves the one being drawn in place.
	std::list<WidgetView> views = std::list<WidgetView>(1);
	WidgetView* currentView = nullptr;
	int focusedViewId = 0;

	void ClearSearchState(bool clearBuffer);
	/** @brief The settings search input at the cursor; Ctrl+F focuses it and starts a fresh search. */
	void DrawSearchInput(const char* searchId, float width);
	virtual void NavigateToSearchResult(const SearchResult& result);
};

/**
 * @brief A widget that edits a copy of its form's fields: compared against the last saved copy for unsaved
 *        changes, handed to the undo history, and reverted to the form's vanilla values.
 * @tparam TSettings The edited fields; needs operator==.
 */
template <class TSettings>
class SettingsWidget : public Widget
{
public:
	using Settings = TSettings;

	/** @brief Puts the vanilla values back and applies them to the form. */
	void RevertChanges() override
	{
		settings = vanillaSettings;
		RequestApply();
	}
	void RequestApply() override
	{
		GameThread::Write("CS Editor: apply a widget to its form", [this, edits = settings]() mutable { ApplyChanges(edits); });
	}
	bool HasUnsavedChanges() const override { return !(settings == originalSettings); }
	UndoHistory::SnapshotPtr CaptureEdits() const override { return UndoHistory::Capture(settings); }
	void RestoreEdits(const UndoHistory::Snapshot& snapshot) override
	{
		settings = UndoHistory::Get<Settings>(snapshot);
		RequestApply();
	}

protected:
	/** @brief Game thread. Writes a copy of the settings to the live game form. The parameter hides the member, which the menu may be changing. */
	virtual void ApplyChanges(Settings& settings) = 0;

	/** @brief Records the form's current settings as both its vanilla and its saved state. Call once the
	 *  constructor has read them from the game. */
	void CaptureVanillaSettings() { vanillaSettings = originalSettings = settings; }

	/**
	 * @brief Resets settings to vanilla, lets readSaved overlay the saved js on them, records the result as saved
	 * and applies it. A save that makes readSaved throw is dropped for vanilla.
	 */
	template <class ReadSaved>
	void LoadSavedSettings(ReadSaved&& readSaved)
	{
		settings = vanillaSettings;
		if (!js.empty()) {
			try {
				readSaved();
			} catch (const std::exception& e) {
				logger::error("{} {}: Failed to load from JSON: {}", GetWidgetTypeName(), GetEditorID(), e.what());
				settings = vanillaSettings;
			}
		}
		originalSettings = settings;
		RequestApply();
	}

	/** @brief LoadSavedSettings for Settings with JSON serializers: saved keys override vanilla, missing ones keep it. */
	void LoadSavedSettings()
	{
		LoadSavedSettings([this] {
			json merged = vanillaSettings;
			merged.update(js, true);
			settings = merged.template get<Settings>();
		});
	}

	/** @brief Reads js[key] into field when the save has that key, for LoadSavedSettings callbacks. */
	template <class T>
	void ReadSaved(const char* key, T& field) const
	{
		if (const auto it = js.find(key); it != js.end())
			it->get_to(field);
	}

	/** @brief Stores settings in js through their JSON serializers and records them as saved. */
	void SaveSettingsToJson()
	{
		js = settings;
		originalSettings = settings;
	}

	Settings settings;
	/// The last loaded or saved state.
	Settings originalSettings;
	/// The form's values before any edit was applied.
	Settings vanillaSettings;
};

/** @brief Lightweight widget for caching form data without full editing functionality. */
class SimpleFormWidget : public Widget
{
public:
	void DrawWidget() override {}
	const char* GetWidgetTypeName() const override { return ""; }
	void LoadSettings() override {}
	void SaveSettings() override {}
	void RequestApply() override {}
};
