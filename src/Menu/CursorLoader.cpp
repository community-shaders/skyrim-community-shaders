#include "PCH.h"

#include "CursorLoader.h"
#include "HardwareCursor.h"
#include "Menu.h"
#include "Utils/Logging.h"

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

		void ForEachSlot(const Menu::ThemeSettings& theme, auto&& fn)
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
				fn(slot.cursor, slot.defaultFile, theme.Cursor.Types[static_cast<size_t>(slot.cursor)]);
			}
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

		/** @brief The cursor file's pixels, for the Windows cursor. Empty when it can't be read or decoded. */
		HardwareCursor::Image LoadImage(const std::filesystem::path& path, const ImVec2& hotspot)
		{
			HardwareCursor::Image image;
			auto* pixels = stbi_load(path.string().c_str(), &image.width, &image.height, nullptr, 4);
			if (!pixels)
				return {};
			image.pixels.assign(pixels, pixels + static_cast<size_t>(image.width) * image.height * 4);
			image.hotspot = hotspot;
			stbi_image_free(pixels);
			return image;
		}

		/** @brief The theme whose folder has the image: the selected theme, else the slot's source theme. Empty when neither does. */
		std::string FindSourceTheme(const Menu& menu, const Menu::ThemeSettings::CursorImageSettings& settings, const char* defaultFile)
		{
			for (const auto& themeName : { menu.GetSettings().SelectedThemePreset, settings.SourceTheme }) {
				if (!themeName.empty() && IsUsableFile(Util::PathHelpers::GetThemesPath() / themeName / EffectiveFile(settings, defaultFile))) {
					return themeName;
				}
			}
			return {};
		}

		std::filesystem::path ResolvePath(const Menu& menu, const Menu::ThemeSettings::CursorImageSettings& settings, const char* defaultFile)
		{
			const auto fileName = EffectiveFile(settings, defaultFile);
			if (const auto themeName = FindSourceTheme(menu, settings, defaultFile); !themeName.empty()) {
				return Util::PathHelpers::GetThemesPath() / themeName / fileName;
			}
			const auto sharedPath = Util::PathHelpers::GetCursorsPath() / fileName;
			return IsUsableFile(sharedPath) ? sharedPath : std::filesystem::path{};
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
		ForEachSlot(theme, [&](ImGuiMouseCursor cursor, const char* defaultFile, const Menu::ThemeSettings::CursorImageSettings& settings) {
			if (auto themeName = FindSourceTheme(menu, settings, defaultFile); !themeName.empty()) {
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

	bool Reload(Menu* menu)
	{
		if (!menu) {
			return false;
		}

		Shutdown();

		if (!menu->GetSettings().Theme.UseCustomCursor) {
			return true;
		}

		auto* device = globals::d3d::device;
		static Util::OnceFlag loggedMissingDevice;
		if (!device) {
			if (loggedMissingDevice.First())
				logger::warn("CursorLoader::Reload: D3D device is null; will retry when available");
			return false;
		}
		loggedMissingDevice.Reset();

		MigrateLegacyCursorSettings(menu->GetSettings().Theme);
		const auto& theme = menu->GetSettings().Theme;

		int loadedCount = 0;
		int failedCount = 0;
		HardwareCursor::Images images;
		ForEachSlot(theme, [&](ImGuiMouseCursor cursor, const char* defaultFile, const Menu::ThemeSettings::CursorImageSettings& settings) {
			const auto path = ResolvePath(*menu, settings, defaultFile);
			if (path.empty()) {
				return;
			}

			ID3D11ShaderResourceView* srv = nullptr;
			ImVec2 size{};
			if (!Util::LoadTextureFromFile(device, path.string().c_str(), &srv, size)) {
				++failedCount;
				return;
			}

			auto& loaded = g_cursors[static_cast<size_t>(cursor)];
			loaded.texture = srv;
			loaded.size = size;
			loaded.hotspot = ImVec2(settings.HotspotX, settings.HotspotY);
			images[static_cast<size_t>(cursor)] = LoadImage(path, loaded.hotspot);
			++loadedCount;
		});
		HardwareCursor::SetImages(std::move(images));

		if (loadedCount == 0) {
			logger::warn("CursorLoader::Reload: No cursor images found under Themes/<preset>/ or Interface/CommunityShaders/Cursors/");
		} else {
			if (failedCount > 0) {
				logger::warn("CursorLoader::Reload: Loaded {} custom cursor image(s); {} file(s) failed to decode", loadedCount, failedCount);
			} else {
				logger::info("CursorLoader::Reload: Loaded {} custom cursor image(s)", loadedCount);
			}
		}
		return true;
	}

	float GetScale(const Menu::ThemeSettings& theme)
	{
		return (theme.Cursor.Scale > 0.0f ? theme.Cursor.Scale : 1.0f) * ImGui::GetStyle().MouseCursorScale;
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

		const float scale = GetScale(theme);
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
