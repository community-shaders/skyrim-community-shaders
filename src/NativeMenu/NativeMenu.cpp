#include "NativeMenu/NativeMenu.h"

#include "NativeMenu/Vendor/SystemMenuHook.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "State.h"

#include <atomic>

namespace NativeMenu
{
	namespace
	{
		std::atomic<std::uint32_t> g_unfinishedSaves{ 0 };  // posted, or running on the ImGui frame's thread
	}

	void __stdcall CommitAndSave(float)
	{
		if (!globals::state || !globals::menu)
			return;
		// A save lifts the scene's values off the features and puts them back, which only the thread that draws the ImGui frame may do.
		g_unfinishedSaves.fetch_add(1, std::memory_order_acq_rel);
		globals::menu->PostUiTask([] {
			globals::state->Save();
			g_unfinishedSaves.fetch_sub(1, std::memory_order_acq_rel);
		});
	}

	void FinishSaves()
	{
		if (g_unfinishedSaves.load(std::memory_order_acquire) == 0)
			return;
		globals::state->Save();
	}

	bool IsFeatureEditable(const std::string& featureShortName)
	{
		auto* sceneSettingsManager = globals::sceneSettingsManager;
		return !sceneSettingsManager || !sceneSettingsManager->IsFeatureSceneControlledInGameMenu(featureShortName);
	}

	void RegisterRows(const char* tab, const std::vector<Row>& rows)
	{
		for (const auto& row : rows) {
			const std::string description = row.description ? row.description : std::string{};

			switch (row.type) {
			case RowType::kHeading:
				Engine::AddLabel(tab, row.getText, Engine::Align::kCenter);
				break;
			case RowType::kCheckbox:
				Engine::AddSetting(tab, Engine::Type::kCheckbox, row.label, row.getValue, row.setValue,
					row.defaultValue, {}, row.isEnabled, nullptr, description, row.commit);
				break;
			case RowType::kDropdown:
				Engine::AddSetting(tab, Engine::Type::kDropdown, row.label, row.getValue, row.setValue,
					row.defaultValue, row.options, row.isEnabled, nullptr, description, row.commit);
				break;
			case RowType::kSlider:
				Engine::AddSetting(tab, Engine::Type::kSlider, row.label, row.getValue, row.setValue,
					row.defaultValue, {}, row.isEnabled, row.formatValue, description, row.commit);
				break;
			case RowType::kButton:
				Engine::AddButton(tab, row.label, row.onPress, description, row.isEnabled);
				break;
			}
		}
	}

	void Register()
	{
		Vendor::SystemMenuHook::Install();
		RegisterRows(T("native_menu.graphics.tab", "Graphics"), GraphicsRows());
	}
}
