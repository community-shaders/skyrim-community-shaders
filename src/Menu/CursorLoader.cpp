#include "PCH.h"

#include "CursorLoader.h"
#include "HardwareCursor.h"
#include "Menu.h"
#include "Utils/FileLane.h"
#include "Utils/Logging.h"

#include <array>
#include <fstream>
#include <iterator>

#include <stb_image.h>

namespace Util::CursorLoader
{
	namespace
	{
		struct LoadedCursor
		{
			ID3D11ShaderResourceView* texture = nullptr;
			ImVec2 size{};
			ImVec2 hotspot{};

			void Release()
			{
				if (texture) {
					texture->Release();
					texture = nullptr;
				}
				size = {};
				hotspot = {};
			}
		};

		eastl::array<LoadedCursor, ImGuiMouseCursor_COUNT> g_cursors = {};

		using SlotSettings = decltype(Menu::ThemeSettings::CursorSettings::Types);

		void ForEachSlot(const SlotSettings& types, auto&& fn)
		{
			static constexpr struct
			{
				ImGuiMouseCursor cursor;
				const char* defaultFile;
			} kSlots[] = {
				{ ImGuiMouseCursor_Arrow, "cursor.png" },
				{ ImGuiMouseCursor_TextInput, "cursor_text.png" },
				{ ImGuiMouseCursor_ResizeAll, "cursor_resize_all.png" },
				{ ImGuiMouseCursor_ResizeNS, "cursor_resize_ns.png" },
				{ ImGuiMouseCursor_ResizeEW, "cursor_resize_ew.png" },
				{ ImGuiMouseCursor_ResizeNESW, "cursor_resize_nesw.png" },
				{ ImGuiMouseCursor_ResizeNWSE, "cursor_resize_nwse.png" },
				{ ImGuiMouseCursor_Hand, "cursor_hand.png" },
				{ ImGuiMouseCursor_NotAllowed, "cursor_not_allowed.png" },
			};
			for (const auto& slot : kSlots) {
				fn(slot.cursor, slot.defaultFile, types[static_cast<size_t>(slot.cursor)]);
			}
		}

		/** @brief Empty when the file can't be read or decoded. */
		HardwareCursor::Image LoadImage(const std::filesystem::path& path, const ImVec2& hotspot)
		{
			HardwareCursor::Image image;
			std::ifstream file(path, std::ios::binary);
			const std::vector<char> bytes{ std::istreambuf_iterator<char>(file), {} };
			auto* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &image.width, &image.height, nullptr, 4);
			if (!pixels)
				return {};
			image.pixels.assign(pixels, pixels + static_cast<size_t>(image.width) * image.height * 4);
			image.hotspot = hotspot;
			stbi_image_free(pixels);
			return image;
		}

		std::string EffectiveFile(const Menu::ThemeSettings::CursorImageSettings& settings, const char* defaultFile)
		{
			return !settings.File.empty() ? settings.File : defaultFile;
		}

		bool IsUsableFile(const std::filesystem::path& path)
		{
			std::error_code ec;
			return (Util::IsPathWithinDirectory(Util::PathHelpers::GetThemesPath(), path) ||
					   Util::IsPathWithinDirectory(Util::PathHelpers::GetCursorsPath(), path)) &&
			       std::filesystem::exists(path, ec);
		}

		/** @brief The theme whose folder has the image: the selected theme, else the slot's source theme. Empty when neither does. */
		std::string FindSourceTheme(const std::string& selectedTheme, const Menu::ThemeSettings::CursorImageSettings& settings, const char* defaultFile)
		{
			for (const auto& themeName : { selectedTheme, settings.SourceTheme }) {
				if (!themeName.empty() && IsUsableFile(Util::PathHelpers::GetThemesPath() / themeName / EffectiveFile(settings, defaultFile))) {
					return themeName;
				}
			}
			return {};
		}

		std::filesystem::path ResolvePath(const std::string& selectedTheme, const Menu::ThemeSettings::CursorImageSettings& settings, const char* defaultFile)
		{
			const auto fileName = EffectiveFile(settings, defaultFile);
			if (const auto themeName = FindSourceTheme(selectedTheme, settings, defaultFile); !themeName.empty()) {
				return Util::PathHelpers::GetThemesPath() / themeName / fileName;
			}
			const auto sharedPath = Util::PathHelpers::GetCursorsPath() / fileName;
			return IsUsableFile(sharedPath) ? sharedPath : std::filesystem::path{};
		}

		struct ReadCursors
		{
			std::array<winrt::com_ptr<ID3D11ShaderResourceView>, ImGuiMouseCursor_COUNT> textures;
			std::array<ImVec2, ImGuiMouseCursor_COUNT> sizes{};
			HardwareCursor::Images images;  // the same, for Windows
			int loadedCount = 0;
			int failedCount = 0;
		};

		/** @brief Any thread. */
		ReadCursors ReadCursorFiles(const std::string& selectedTheme, const SlotSettings& types)
		{
			ReadCursors read;
			try {
				ForEachSlot(types, [&](ImGuiMouseCursor cursor, const char* defaultFile, const Menu::ThemeSettings::CursorImageSettings& settings) {
					const auto path = ResolvePath(selectedTheme, settings, defaultFile);
					if (path.empty()) {
						return;
					}

					const auto slot = static_cast<size_t>(cursor);
					auto image = LoadImage(path, ImVec2(settings.HotspotX, settings.HotspotY));
					if (image.pixels.empty() || !Util::LoadTextureFromPixels(globals::d3d::device, path.string().c_str(), image.pixels, image.width, image.height, read.textures[slot].put(), read.sizes[slot])) {
						++read.failedCount;
						return;
					}
					read.images[slot] = std::move(image);
					++read.loadedCount;
				});
			} catch (const std::exception& e) {
				logger::warn("The theme's cursors could not all be read: {}", e.what());
			}
			return read;
		}

		void InstallCursors(ReadCursors a_read)
		{
			Shutdown();
			for (size_t slot = 0; slot < g_cursors.size(); ++slot) {
				if (!a_read.textures[slot])
					continue;
				// The hotspot of the settings the file was read with, as the hardware cursor has it. The theme may have changed since.
				g_cursors[slot] = { a_read.textures[slot].detach(), a_read.sizes[slot], a_read.images[slot].hotspot };
			}
			HardwareCursor::SetImages(std::move(a_read.images));

			if (a_read.loadedCount == 0) {
				logger::warn("No cursor images found under Themes/<preset>/ or Interface/CommunityShaders/Cursors/");
			} else if (a_read.failedCount > 0) {
				logger::warn("Loaded {} custom cursor image(s); {} file(s) failed to decode", a_read.loadedCount, a_read.failedCount);
			} else {
				logger::info("Loaded {} custom cursor image(s)", a_read.loadedCount);
			}
		}
	}

	void MigrateLegacyCursorSettings(Menu::ThemeSettings& theme)
	{
		auto& types = theme.Cursor.Types;
		auto& arrow = types[ImGuiMouseCursor_Arrow];
		if (arrow.File.empty() && !theme.Cursor.File.empty()) {
			arrow.File = theme.Cursor.File;
			arrow.HotspotX = theme.Cursor.HotspotX;
			arrow.HotspotY = theme.Cursor.HotspotY;
		}
	}

	void RecordSourceThemes(const Menu& menu, Menu::ThemeSettings& theme)
	{
		ForEachSlot(theme.Cursor.Types, [&](ImGuiMouseCursor cursor, const char* defaultFile, const Menu::ThemeSettings::CursorImageSettings& settings) {
			if (auto themeName = FindSourceTheme(menu.GetSettings().SelectedThemePreset, settings, defaultFile); !themeName.empty()) {
				theme.Cursor.Types[static_cast<size_t>(cursor)].SourceTheme = std::move(themeName);
			}
		});
	}

	int GetLoadedCount()
	{
		int count = 0;
		for (const auto& cursor : g_cursors) {
			if (cursor.texture) {
				++count;
			}
		}
		return count;
	}

	void Shutdown()
	{
		for (auto& cursor : g_cursors) {
			cursor.Release();
		}
		HardwareCursor::SetImages({});
	}

	void UpdateReload(Menu& menu, bool& pending)
	{
		// Never destroyed: an image not taken yet may outlive the device.
		static auto* read = new Util::FileRead<ReadCursors>();
		auto& theme = menu.GetSettings().Theme;
		if (!theme.UseCustomCursor) {
			if (pending || read->Pending()) {
				read->Cancel();
				Shutdown();
				pending = false;
			}
			return;
		}
		if (auto cursors = read->Take()) {
			InstallCursors(std::move(*cursors));
		}
		// One read at a time, so the cursors also follow a setting that changes every frame.
		if (pending && !read->Pending() && globals::d3d::device) {
			pending = false;
			MigrateLegacyCursorSettings(theme);
			read->Start(Util::MenuFiles(), [selectedTheme = menu.GetSettings().SelectedThemePreset, types = theme.Cursor.Types] {
				return ReadCursorFiles(selectedTheme, types);
			});
		}
	}

	void DrawCustomCursor(const Menu& menu)
	{
		const auto& theme = menu.GetSettings().Theme;
		if (!theme.UseCustomCursor) {
			return;
		}

		auto& io = ImGui::GetIO();
		if (!io.MouseDrawCursor) {
			return;
		}

		const auto active = ImGui::GetMouseCursor();
		if (active <= ImGuiMouseCursor_None || active >= ImGuiMouseCursor_COUNT) {
			return;
		}

		const auto& loaded = g_cursors[static_cast<size_t>(active)];
		if (!loaded.texture) {
			return;
		}

		ImGui::SetMouseCursor(ImGuiMouseCursor_None);

		const float scale = (theme.Cursor.Scale > 0.0f ? theme.Cursor.Scale : 1.0f) * ImGui::GetStyle().MouseCursorScale;
		const ImVec2 drawSize{ loaded.size.x * scale, loaded.size.y * scale };
		const ImVec2 hotspot{ loaded.hotspot.x * scale, loaded.hotspot.y * scale };
		const ImVec2 pos{ io.MousePos.x - hotspot.x, io.MousePos.y - hotspot.y };

		ImGui::GetForegroundDrawList()->AddImage(
			reinterpret_cast<ImTextureID>(loaded.texture),
			pos,
			{ pos.x + drawSize.x, pos.y + drawSize.y },
			{},
			{ 1.0f, 1.0f },
			IM_COL32_WHITE);
	}
}
