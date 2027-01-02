#include "ResourceBrowser.h"

#include "Files.h"
#include "Utils/UI.h"

#include <cctype>
#include <imgui_stdlib.h>
#include <utility>

namespace SkinEditor
{
	namespace
	{
		constexpr const char* Root = "textures";

		std::string Lower(std::string a_text)
		{
			std::transform(a_text.begin(), a_text.end(), a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}
		// Relative to the working directory, so that a mod manager's virtual Data folder is what gets listed.
		std::filesystem::path OnDisk(const std::string& a_directory)
		{
			return std::filesystem::path("Data") / std::filesystem::u8path(a_directory);
		}
		std::string Parent(const std::string& a_path)
		{
			const auto split = a_path.rfind('/');
			return split == std::string::npos ? std::string(Root) : a_path.substr(0, split);
		}
		std::string StartDirectory(const std::string& a_start)
		{
			auto directory = Lower(a_start);
			std::replace(directory.begin(), directory.end(), '\\', '/');
			if (directory.starts_with("data/"))
				directory.erase(0, 5);
			if (!directory.starts_with("textures/"))
				return Root;
			return Parent(directory);
		}
		ResourceBrowser::Listing List(std::string a_directory, bool a_nearest, const std::string& a_suffix)
		{
			ResourceBrowser::Listing result;
			// The hint may come from an archive: show the nearest folder that exists loose.
			for (std::error_code error; a_nearest && a_directory != Root && !std::filesystem::is_directory(OnDisk(a_directory), error);)
				a_directory = Parent(a_directory);
			result.directory = std::move(a_directory);
			try {
				for (const auto& entry : std::filesystem::directory_iterator(OnDisk(result.directory))) {
					auto name = UTF8(entry.path().filename());
					if (entry.is_directory())
						result.folders.push_back(std::move(name));
					else if (Lower(name).ends_with(a_suffix))
						result.files.push_back(std::move(name));
				}
			} catch (const std::exception& e) {
				result.error = e.what();
			}
			const auto order = [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); };
			std::sort(result.folders.begin(), result.folders.end(), order);
			std::sort(result.files.begin(), result.files.end(), order);
			return result;
		}
		/** @brief Asks for the folder once, and shows it when it is read. */
		void Refresh(ResourceBrowser& a_state, std::string_view a_suffix)
		{
			if (!a_state.listed) {
				a_state.listed = true;
				a_state.listing.Start(SkinFiles::Lane(), [directory = a_state.directory, nearest = std::exchange(a_state.nearest, false), suffix = std::string(a_suffix)] {
					return List(directory, nearest, suffix);
				});
			}
			if (auto listing = a_state.listing.Take()) {
				a_state.shown = std::move(*listing);
				a_state.directory = a_state.shown.directory;
			}
		}
		void Enter(ResourceBrowser& a_state, std::string a_directory)
		{
			a_state.directory = std::move(a_directory);
			a_state.filter.clear();
			a_state.listed = false;
		}
	}

	void OpenResourceBrowser(ResourceBrowser& a_state, const std::string& a_start)
	{
		a_state = {};
		a_state.directory = StartDirectory(a_start);
		a_state.nearest = true;
		ImGui::OpenPopup("##skin_resource_browser");
	}

	std::optional<std::string> ResourcePicker(ResourceBrowser& a_state, const char* a_label, const std::string& a_start, std::string_view a_suffix)
	{
		if (Util::Button(a_label))
			OpenResourceBrowser(a_state, a_start);
		return ResourceBrowserPopup(a_state, a_suffix);
	}

	std::optional<std::string> ResourceBrowserPopup(ResourceBrowser& a_state, std::string_view a_suffix)
	{
		std::optional<std::string> chosen;
		if (!ImGui::BeginPopup("##skin_resource_browser"))
			return chosen;
		Refresh(a_state, a_suffix);
		const auto& shown = a_state.shown;
		ImGui::TextUnformatted(T("feature.skin.browser_title", "Game Data folder, as the game sees it"));
		// The folder whose entries are listed below: the next one's may still be read.
		ImGui::TextDisabled("%s/", (shown.directory.empty() ? a_state.directory : shown.directory).c_str());
		ImGui::BeginDisabled(a_state.directory == Root);
		if (Util::Button(T("feature.skin.browser_up", "Up")))
			Enter(a_state, Parent(a_state.directory));
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (Util::Button(T("feature.skin.refresh_surfaces", "Refresh")))
			a_state.listed = false;
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
		ImGui::InputTextWithHint("##filter", T("feature.skin.browser_filter", "Filter this folder"), &a_state.filter);
		if (!shown.error.empty())
			ImGui::TextWrapped("%s", shown.error.c_str());
		std::string enter;
		if (ImGui::BeginChild("##entries", ImVec2(ImGui::GetFontSize() * 36, ImGui::GetFontSize() * 22), ImGuiChildFlags_Borders)) {
			const auto filter = Lower(a_state.filter);
			const auto visible = [&](const std::string& name) { return filter.empty() || Lower(name).find(filter) != std::string::npos; };
			for (const auto& folder : shown.folders)
				if (visible(folder) && ImGui::Selectable((folder + "/").c_str(), false, ImGuiSelectableFlags_NoAutoClosePopups))
					enter = shown.directory + "/" + folder;
			for (const auto& file : shown.files)
				if (visible(file) && ImGui::Selectable(file.c_str()))
					chosen = Lower(shown.directory + "/" + file);
			if (!a_state.listing.Pending() && shown.folders.empty() && shown.files.empty() && shown.error.empty())
				ImGui::TextDisabled("%s", T("feature.skin.browser_empty", "No matching loose files here."));
		}
		ImGui::EndChild();
		ImGui::TextDisabled("%s", T("feature.skin.browser_archive_hint", "Files packed in a BSA are not listed; enter their resource path as text instead."));
		if (!enter.empty())
			Enter(a_state, std::move(enter));
		if (chosen || Util::Button(T("feature.skin.cancel", "Cancel")))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return chosen;
	}
}
