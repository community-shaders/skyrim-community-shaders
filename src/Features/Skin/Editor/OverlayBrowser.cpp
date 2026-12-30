#include "OverlayBrowser.h"

#include "Files.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "ResourceBrowser.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/UI.h"

#include <imgui_internal.h>

namespace SkinEditor
{
	namespace
	{
		using SkinSurfaces::Part;
		constexpr auto Overlays = "textures/actors/character/overlays";
		constexpr auto Sources = "textures/communityshaders/skinoverlays/sources";

		void DrawThumbnail(const OverlayThumbnails::Image& a_image, ImVec2 a_origin, float a_side)
		{
			const float scale = a_side / static_cast<float>(std::max(a_image.width, a_image.height));
			const float w = static_cast<float>(a_image.width) * scale;
			const float h = static_cast<float>(a_image.height) * scale;
			const ImVec2 top{ a_origin.x + (a_side - w) * 0.5f, a_origin.y + (a_side - h) * 0.5f };
			const ImVec2 bottom{ top.x + w, top.y + h };
			auto* list = ImGui::GetWindowDrawList();
			ImGui::RenderColorRectWithAlphaCheckerboard(list, top, bottom, ImGui::GetColorU32(ImGuiCol_WindowBg, 0.4f), a_side / 16, {});
			list->AddImage(reinterpret_cast<ImTextureID>(a_image.view.get()), top, bottom);
		}

		const char* FormatName(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
				return "BC1";
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
				return "BC2";
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
				return "BC3";
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				return "BC7";
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return "BGRA8";
			default:
				return "RGBA8";
			}
		}

		// A part directory under Sources is authoritative. Existing packs often mix several
		// parts in one folder, so look at the filename before guessing from its ancestors.
		Part Classify(std::string_view a_path, bool a_authored)
		{
			if (a_authored) {
				const auto first = a_path.substr(0, a_path.find('/'));
				if (first == "head")
					return Part::Head;
				if (first == "body")
					return Part::Body;
				if (first == "hands")
					return Part::Hands;
				if (first == "feet")
					return Part::Feet;
				if (first == "other")
					return Part::Other;
			}
			constexpr std::string_view head[] = { "head", "face", "facepaint", "makeup", "blush", "blushes", "eyeliner", "eyeliners",
				"eyeshadow", "eyeshadows", "lips", "lipstick", "mouth", "chin", "cheeks", "brows" };
			constexpr std::string_view body[] = { "body", "bodypaint", "torso", "arm", "arms", "leg", "legs", "back", "chest",
				"shoulder", "belly", "stomach", "breast", "thigh" };
			constexpr auto letters = "abcdefghijklmnopqrstuvwxyz";
			while (!a_path.empty()) {
				const auto end = a_path.find_last_of(letters);
				if (end == std::string_view::npos)
					break;
				const auto start = a_path.find_last_not_of(letters, end) + 1;
				const auto word = a_path.substr(start, end - start + 1);
				if (std::ranges::contains(head, word))
					return Part::Head;
				if (std::ranges::contains(body, word))
					return Part::Body;
				if (word == "hand" || word == "hands" || word == "handpaint")
					return Part::Hands;
				if (word == "feet" || word == "foot" || word == "footpaint" || word == "toes")
					return Part::Feet;
				a_path = a_path.substr(0, start);
			}
			return Part::Other;
		}
	}

	void OverlayBrowser::Index()
	{
		namespace fs = std::filesystem;
		folders.clear();
		incomplete = false;
		for (const std::string_view root : { Sources, Overlays }) {
			const auto base = fs::path("Data") / root;
			std::error_code ec;
			fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
			if (ec == std::errc::no_such_file_or_directory)
				continue;
			for (; !ec && it != end; it.increment(ec)) {
				std::error_code status;
				if (!it->is_regular_file(status) || Util::ToLower(UTF8(it->path().extension())) != ".dds")
					continue;
				const auto relative = Util::PathHelpers::ToGenericUtf8(it->path().lexically_relative(base));
				const auto key = Util::ToLower(relative);
				const auto part = Classify(key, root == Sources);
				auto path = std::format("{}/{}", root, key);
				const auto split = relative.rfind('/');
				auto& folder = folders[path.substr(0, path.rfind('/'))];
				if (folder.label.empty())
					folder.label = split == std::string::npos ? root.substr(root.rfind('/') + 1) : std::string_view(relative).substr(0, split);
				folder.files.push_back({ relative.substr(split + 1), std::move(path), part });
			}
			incomplete |= static_cast<bool>(ec);
		}
		for (auto& [path, folder] : folders)
			std::ranges::sort(folder.files, {}, &File::path);
		indexed = true;
	}

	void OverlayBrowser::Filter()
	{
		const auto query = Util::ToLower(search);
		for (auto& [path, folder] : folders) {
			folder.matches.clear();
			for (size_t i = 0; i < folder.files.size(); ++i) {
				const auto& file = folder.files[i];
				if ((!category || static_cast<int>(file.part) + 1 == category) && file.path.find(query) != std::string::npos)
					folder.matches.push_back(i);
			}
		}
	}

	void OverlayBrowser::Open(ResourceBrowser& a_browser, SkinSurfaces::Part a_part, const std::string& a_source)
	{
		Close();
		original = a_source;
		rebuild = true;
		target = a_part;
		search.clear();
		browseFolders = false;
		const auto& last = lastDirectory[static_cast<size_t>(target)];
		const std::string& directory = last.empty() ? Overlays : last;
		OpenResourceBrowser(a_browser, a_source.empty() ? directory + "/" : a_source);
	}

	void OverlayBrowser::Close()
	{
		lastDraw = -1;
		original.clear();
		thumbnails.Clear();
	}

	std::optional<std::string> OverlayBrowser::Draw(const std::string& a_directory)
	{
		const auto parts = SkinSurfaces::PartNames();
		const char* labels[] = { T("feature.skin.filter_all", "All"), parts[0], parts[1], parts[2], parts[3], parts[4] };
		bool reset = Util::SegmentedControl("##overlay_parts", labels, std::size(labels), category);
		const char* views[] = { "DDS", T("feature.skin.overlay_list", "List") };
		reset |= Util::SegmentedControl("##overlay_views", views, std::size(views), view);
		const bool listView = view == 1;
		const float width = ImGui::GetFontSize() * 36;
		const auto icon = Icons::TI(ICON_TI_FOLDER_OPEN);
		const auto browse = T("feature.skin.overlay_browse", "Browse folders");
		const auto buttons = Util::MeasureLabeledButton(icon, browse) + Util::IconButtonSize() + ImGui::GetStyle().ItemSpacing.x * 2;
		reset |= Util::SearchField("##overlay_filter", search, T("feature.skin.overlay_search", "Search overlays..."), std::max(ImGui::GetFontSize() * 6, width - buttons), true);
		ImGui::SameLine();
		if (Util::LabeledButton("##browse", icon, browse))
			browseFolders = true;
		Util::AddTooltip(a_directory.c_str());
		ImGui::SameLine();
		if (Util::IconButton("##refresh", Icons::TI(ICON_TI_REFRESH), T("feature.skin.refresh_surfaces", "Refresh")))
			indexed = false;

		reset |= rebuild || !indexed || ImGui::IsWindowAppearing();
		if (!indexed) {
			Index();
			rebuild = true;
		}
		if (rebuild) {
			thumbnails.Clear();
			rebuild = false;
		}
		if (category != static_cast<int>(target) + 1)
			Util::Text::WrappedSecondary("%s", I18n::GetSingleton()->Format("feature.skin.overlay_apply_target", { { "part", parts[static_cast<size_t>(target)] } },
																	   "Layers apply to the selected {part} material.")
												   .c_str());
		if (incomplete)
			Util::Text::WrappedWarning("%s", T("feature.skin.overlay_index_error", "Some overlay folders could not be read."));
		auto& location = locations[category];
		auto& scroll = listView ? location.listScroll : location.gridScroll;
		const bool searching = !search.empty();
		if (reset) {
			Filter();
			ImGui::SetNextWindowScroll({ 0, searching ? 0 : scroll });
		}
		std::optional<std::string> chosen;
		ImGui::PushID(category);
		const char* results = searching ? "##overlay_search_results" : listView ? "##overlay_list_results" :
		                                                                          "##overlay_results";
		if (ImGui::BeginChild(results, { width, std::min(ImGui::GetFontSize() * 23, ImGui::GetIO().DisplaySize.y * 0.48f) }, ImGuiChildFlags_Borders)) {
			if (!searching) {
				// Add and replace can open different popup windows. A new child needs one layout pass.
				if (reset && scroll > ImGui::GetScrollMaxY())
					ImGui::SetScrollY(scroll);
				else
					scroll = ImGui::GetScrollY();
			}
			const auto draw = [&](const std::string& path, const Folder& folder) {
				if (folder.matches.empty())
					return;
				if (!searching && location.firstFolder.empty()) {
					location.firstFolder = path;
					location.expanded.insert(path);
				}
				if (reset)
					ImGui::SetNextItemOpen(searching || location.expanded.contains(path));
				const bool open = ImGui::TreeNodeEx(path.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth, "%s  (%zu)", folder.label.c_str(), folder.matches.size());
				if (!searching && ImGui::IsItemToggledOpen()) {
					if (open)
						location.expanded.insert(path);
					else
						location.expanded.erase(path);
				}
				Util::AddTooltip(path.c_str());
				if (!open)
					return;
				const auto gap = ImGui::GetStyle().ItemSpacing;
				const float available = ImGui::GetContentRegionAvail().x;
				const int columns = listView ? 1 : std::max(1, static_cast<int>((available + gap.x) / (ImGui::GetFontSize() * 7.5f + gap.x)));
				const float side = (available - (columns - 1) * gap.x) / columns;
				const float height = listView ? ImGui::GetTextLineHeight() : side + ImGui::GetTextLineHeightWithSpacing();
				ImGuiListClipper clipper;
				clipper.Begin((static_cast<int>(folder.matches.size()) + columns - 1) / columns, height + gap.y);
				while (clipper.Step()) {
					for (int i = clipper.DisplayStart * columns; i < clipper.DisplayEnd * columns && i < static_cast<int>(folder.matches.size()); ++i) {
						const auto& file = folder.files[folder.matches[i]];
						if (i % columns)
							ImGui::SameLine();
						const bool selected = original == file.path;
						ImGui::PushID(file.path.c_str());
						if (ImGui::Selectable("##tile", selected, ImGuiSelectableFlags_NoAutoClosePopups, { side, height }))
							chosen = file.path;
						const auto min = ImGui::GetItemRectMin();
						const auto max = ImGui::GetItemRectMax();
						auto* list = ImGui::GetWindowDrawList();
						const auto* image = listView ? nullptr : &thumbnails.Get(file.path);
						if (image) {
							const ImVec2 end{ min.x + side, min.y + side };
							list->AddRectFilled(min, end, ImGui::GetColorU32(ImGuiCol_FrameBg));
							if (image->view)
								DrawThumbnail(*image, min, side);
							else
								list->AddText(min, ImGui::GetColorU32(ImGuiCol_TextDisabled), image->failed ? T("feature.skin.overlay_no_thumbnail", "Unavailable") : "...");
							if (selected)
								list->AddRect(min, end, ImGui::GetColorU32(Util::Colors::GetAccent()), ImGui::GetStyle().FrameRounding, 0, Util::GetUIScale() * 2);
						}
						list->PushClipRect(min, max, true);
						list->AddText({ min.x, max.y - ImGui::GetTextLineHeight() }, ImGui::GetColorU32(ImGuiCol_Text), file.name.c_str());
						list->PopClipRect();
						if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && ImGui::BeginTooltip()) {
							if (image && image->view) {
								const float zoom = ImGui::GetFontSize() * 14;
								ImGui::Dummy({ zoom, zoom });
								DrawThumbnail(*image, ImGui::GetItemRectMin(), zoom);
								ImGui::Text("%zu × %zu   %s", image->width, image->height, FormatName(image->format));  // i18n-ignore: dimensions and format
							}
							ImGui::TextUnformatted(file.path.c_str());
							ImGui::EndTooltip();
						}
						ImGui::PopID();
					}
				}
				ImGui::TreePop();
			};
			// Keep the folder order stable when selecting a DDS changes the file browser's directory.
			const auto& first = location.firstFolder.empty() ? a_directory : location.firstFolder;
			if (auto it = folders.find(first); it != folders.end())
				draw(it->first, it->second);
			for (const auto& [path, folder] : folders)
				if (path != first)
					draw(path, folder);
			if (std::ranges::none_of(folders, [](const auto& pair) { return !pair.second.matches.empty(); }))
				Util::Text::WrappedSecondary("%s", T("feature.skin.overlay_no_results", "No matching overlays. Try All, clear the search or browse folders."));
		}
		ImGui::EndChild();
		ImGui::PopID();
		return chosen;
	}
}
