#include "PCH.h"

#include "IconLoader.h"

#include "Globals.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Utils/D3D.h"
#include "Utils/FileLane.h"
#include "Utils/FileSystem.h"
#include "Utils/PrivateData.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <stb_image.h>
#include <vector>

namespace Util
{
	namespace
	{
		/// {6c1c5f0e-6f6e-4c8e-9a1d-3f0b7b2d5a11}: private data on an icon's full view, holding its per-level views.
		constexpr GUID kIconMipViewsGuid = { 0x6c1c5f0e, 0x6f6e, 0x4c8e, { 0x9a, 0x1d, 0x3f, 0x0b, 0x7b, 0x2d, 0x5a, 0x11 } };

		/** @brief One view per mip of an icon, owned by the full view through D3D private data. */
		struct IconMipViews
		{
			std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> views;
			int width;
			int height;
		};

		/** @brief sRGB byte to linear light, so downsampling averages light rather than encoded values. */
		float SrgbToLinear(uint8_t value)
		{
			static const auto table = [] {
				std::array<float, 256> t{};
				for (size_t i = 0; i < t.size(); i++) {
					const float c = static_cast<float>(i) / 255.0f;
					t[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
				}
				return t;
			}();
			return table[value];
		}

		uint8_t LinearToSrgb(float value)
		{
			value = std::clamp(value, 0.0f, 1.0f);
			const float c = value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
			return static_cast<uint8_t>(std::lround(c * 255.0f));
		}

		/**
		 * @brief Halves an RGBA8 image with a 2x2 box filter. Colour is averaged premultiplied by alpha and in linear
		 * light, so transparent pixels leave no dark fringe and thin strokes keep their brightness.
		 */
		std::vector<uint8_t> HalveRGBA(const std::vector<uint8_t>& src, int w, int h, int& outW, int& outH)
		{
			outW = std::max(1, w / 2);
			outH = std::max(1, h / 2);
			std::vector<uint8_t> dst(static_cast<size_t>(outW) * outH * 4);
			for (int y = 0; y < outH; y++) {
				for (int x = 0; x < outW; x++) {
					float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f, sumA = 0.0f;
					for (int dy = 0; dy < 2; dy++) {
						for (int dx = 0; dx < 2; dx++) {
							const int sx = std::min(x * 2 + dx, w - 1);
							const int sy = std::min(y * 2 + dy, h - 1);
							const uint8_t* px = &src[(static_cast<size_t>(sy) * w + sx) * 4];
							const float alpha = static_cast<float>(px[3]) / 255.0f;
							sumR += SrgbToLinear(px[0]) * alpha;
							sumG += SrgbToLinear(px[1]) * alpha;
							sumB += SrgbToLinear(px[2]) * alpha;
							sumA += alpha;
						}
					}
					uint8_t* out = &dst[(static_cast<size_t>(y) * outW + x) * 4];
					if (sumA > 0.0f) {
						out[0] = LinearToSrgb(sumR / sumA);
						out[1] = LinearToSrgb(sumG / sumA);
						out[2] = LinearToSrgb(sumB / sumA);
					} else {
						out[0] = out[1] = out[2] = 0;
					}
					out[3] = static_cast<uint8_t>(std::lround(sumA * 0.25f * 255.0f));
				}
			}
			return dst;
		}
	}

	bool LoadTextureFromFile(ID3D11Device* device, const char* filename, ID3D11ShaderResourceView** out_srv, ImVec2& out_size)
	{
		int width = 0;
		int height = 0;
		unsigned char* data = stbi_load(filename, &width, &height, nullptr, 4);
		if (data == nullptr) {
			return false;
		}
		std::vector<uint8_t> pixels(data, data + static_cast<size_t>(width) * height * 4);
		stbi_image_free(data);
		return LoadTextureFromPixels(device, filename, std::move(pixels), width, height, out_srv, out_size);
	}

	bool LoadTextureFromPixels(ID3D11Device* device, const char* name, std::vector<uint8_t> pixels, int width, int height, ID3D11ShaderResourceView** out_srv, ImVec2& out_size)
	{
		// The whole mip chain is built here, alpha-correct, because ImGui's sampler never leaves level 0 on its own
		std::vector<std::vector<uint8_t>> levels;
		std::vector<std::pair<int, int>> dims;
		levels.push_back(std::move(pixels));
		dims.emplace_back(width, height);
		while (dims.back().first > 1 || dims.back().second > 1) {
			int nextW = 0;
			int nextH = 0;
			auto next = HalveRGBA(levels.back(), dims.back().first, dims.back().second, nextW, nextH);
			levels.push_back(std::move(next));
			dims.emplace_back(nextW, nextH);
		}

		std::vector<D3D11_SUBRESOURCE_DATA> initial(levels.size());
		for (size_t i = 0; i < levels.size(); i++) {
			initial[i].pSysMem = levels[i].data();
			initial[i].SysMemPitch = static_cast<UINT>(dims[i].first) * 4;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = static_cast<UINT>(levels.size());
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		ID3D11Texture2D* pTexture = nullptr;
		device->CreateTexture2D(&desc, initial.data(), &pTexture);
		if (!pTexture) {
			return false;
		}
		Util::SetResourceName(pTexture, "IconLoader::%s", name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);
		srvDesc.Texture2D.MostDetailedMip = 0;

		HRESULT hr = device->CreateShaderResourceView(pTexture, &srvDesc, out_srv);
		if (FAILED(hr)) {
			pTexture->Release();
			return false;
		}
		Util::SetResourceName(*out_srv, "IconLoader::%s SRV", name);

		// One view per level, so a draw can start from the level nearest its size (see IconLoader::ViewForSize)
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> levelViews(levels.size());
		for (size_t i = 0; i < levels.size(); i++) {
			D3D11_SHADER_RESOURCE_VIEW_DESC levelDesc = srvDesc;
			levelDesc.Texture2D.MipLevels = 1;
			levelDesc.Texture2D.MostDetailedMip = static_cast<UINT>(i);
			device->CreateShaderResourceView(pTexture, &levelDesc, levelViews[i].put());
		}
		PrivateData<IconMipViews>::Make(std::move(levelViews), width, height)->Attach(*out_srv, kIconMipViewsGuid);

		pTexture->Release();

		out_size = ImVec2(static_cast<float>(width), static_cast<float>(height));
		return true;
	}
}

namespace Util::IconLoader
{
	ID3D11ShaderResourceView* ViewForSize(ID3D11ShaderResourceView* texture, const ImVec2& drawSize)
	{
		if (!texture || drawSize.x <= 0.0f || drawSize.y <= 0.0f)
			return texture;
		const auto holder = Util::PrivateData<Util::IconMipViews>::Of(texture, Util::kIconMipViewsGuid);
		if (!holder)
			return texture;
		const auto& mips = holder->value;
		// How many times smaller the icon is drawn than stored; each level halves the source
		const float ratio = std::min(static_cast<float>(mips.width) / drawSize.x, static_cast<float>(mips.height) / drawSize.y);
		ID3D11ShaderResourceView* view = texture;
		if (ratio > 1.0f) {
			const int level = std::clamp(static_cast<int>(std::floor(std::log2(ratio) + ThemeManager::Constants::ICON_MIP_SELECT_BIAS)), 0,
				static_cast<int>(mips.views.size()) - 1);
			if (mips.views[level])
				view = mips.views[level].get();
		}
		return view;
	}

	UIIcons& GetIcons()
	{
		static UIIcons icons;
		return icons;
	}

	bool& PendingReload()
	{
		static bool pending = false;
		return pending;
	}

	void UIIcons::ReleaseAll()
	{
		saveSettings.Release();
		loadSettings.Release();
		deleteSettings.Release();
		clearCache.Release();
		logo.Release();
		logoMonochrome.Release();
		search.Release();
		featureSettingRevert.Release();
		applyToGame.Release();
		pauseTime.Release();
		undo.Release();
		freeCamera.Release();
		playMode.Release();
		discord.Release();
		characters.Release();
		display.Release();
		grass.Release();
		lighting.Release();
		sky.Release();
		landscape.Release();
		water.Release();
		debug.Release();
		materials.Release();
		postProcessing.Release();
	}

	namespace
	{
		struct IconDefinition
		{
			std::string filename;
			ID3D11ShaderResourceView** texture;
			ImVec2* size;
		};

		std::vector<IconDefinition> GetIconDefinitions(Menu* menu)
		{
			auto& icons = GetIcons();
			const bool useMonochrome = menu->GetSettings().Theme.UseMonochromeIcons;
			const bool useMonochromeLogo = menu->GetSettings().Theme.UseMonochromeLogo;
			const std::string iconFolder = useMonochrome ? "Action Icons\\Monochrome\\" : "Action Icons\\";
			const char* logoPath = useMonochromeLogo ? "Community Shaders Logo\\Monochrome\\cs-logo.png" : "Community Shaders Logo\\cs-logo.png";

			return {
				{ iconFolder + "save-settings.png", &icons.saveSettings.texture, &icons.saveSettings.size },
				{ iconFolder + "load-settings.png", &icons.loadSettings.texture, &icons.loadSettings.size },
				{ iconFolder + "clear-cache.png", &icons.clearCache.texture, &icons.clearCache.size },
				{ iconFolder + "delete.png", &icons.deleteSettings.texture, &icons.deleteSettings.size },
				{ logoPath, &icons.logo.texture, &icons.logo.size },
				{ "Community Shaders Logo\\Monochrome\\cs-logo.png", &icons.logoMonochrome.texture, &icons.logoMonochrome.size },
				{ iconFolder + "restore-settings.png", &icons.featureSettingRevert.texture, &icons.featureSettingRevert.size },
				{ iconFolder + "discord.png", &icons.discord.texture, &icons.discord.size },
				{ iconFolder + "apply-to-game.png", &icons.applyToGame.texture, &icons.applyToGame.size },
				{ iconFolder + "pause.png", &icons.pauseTime.texture, &icons.pauseTime.size },
				{ iconFolder + "undo.png", &icons.undo.texture, &icons.undo.size },
				{ iconFolder + "free-camera.png", &icons.freeCamera.texture, &icons.freeCamera.size },
				{ iconFolder + "play-mode.png", &icons.playMode.texture, &icons.playMode.size },

				{ "Categories\\characters.png", &icons.characters.texture, &icons.characters.size },
				{ "Categories\\display.png", &icons.display.texture, &icons.display.size },
				{ "Categories\\grass.png", &icons.grass.texture, &icons.grass.size },
				{ "Categories\\lighting.png", &icons.lighting.texture, &icons.lighting.size },
				{ "Categories\\sky.png", &icons.sky.texture, &icons.sky.size },
				{ "Categories\\landscape.png", &icons.landscape.texture, &icons.landscape.size },
				{ "Categories\\water.png", &icons.water.texture, &icons.water.size },
				{ "Categories\\debug.png", &icons.debug.texture, &icons.debug.size },
				{ "Categories\\materials.png", &icons.materials.texture, &icons.materials.size },
				{ "Categories\\post-processing.png", &icons.postProcessing.texture, &icons.postProcessing.size }
			};
		}

		/** @brief Where one icon's picture may be, best first. */
		struct IconSource
		{
			std::string themed;  // empty: the theme can't replace this icon
			std::string base;
			std::string coloured;  // when a monochrome icon is missing
		};

		struct LoadedIcon
		{
			winrt::com_ptr<ID3D11ShaderResourceView> texture;
			ImVec2 size{};
		};

		std::vector<IconSource> GetIconSources(const Menu& menu, const std::vector<IconDefinition>& a_defs)
		{
			const std::string basePath = Util::PathHelpers::GetIconsPath().string() + "\\";
			const auto& selectedTheme = menu.GetSettings().SelectedThemePreset;
			const auto themeIconsPath = Util::PathHelpers::GetThemesPath() / selectedTheme;
			std::vector<IconSource> sources;
			for (const auto& iconDef : a_defs) {
				IconSource source;
				source.base = basePath + iconDef.filename;
				if (const size_t pos = source.base.find("\\Monochrome"); pos != std::string::npos) {
					source.coloured = source.base;
					source.coloured.erase(pos, 11);  // Remove "\Monochrome"
				}
				// The monochrome logo is the white base the theme list tints per theme; a theme's coloured cs-logo.png must not replace it
				if (!selectedTheme.empty() && iconDef.texture != &GetIcons().logoMonochrome.texture)
					source.themed = (themeIconsPath / std::filesystem::path(iconDef.filename).filename()).string();
				sources.push_back(std::move(source));
			}
			return sources;
		}

		/** @brief Any thread. An icon that can't be read has no texture. */
		std::vector<LoadedIcon> ReadIcons(const std::vector<IconSource>& a_sources)
		{
			std::vector<LoadedIcon> icons;
			int iconsLoaded = 0;
			int iconsThemed = 0;
			for (const auto& source : a_sources) {
				LoadedIcon icon;
				const auto load = [&](const std::string& a_path) {
					return !a_path.empty() && Util::LoadTextureFromFile(globals::d3d::device, a_path.c_str(), icon.texture.put(), icon.size);
				};
				if (load(source.themed))
					++iconsThemed;
				else if (!load(source.base) && !load(source.coloured))
					logger::warn("Failed to load the menu icon {}", source.base);
				if (icon.texture)
					++iconsLoaded;
				icons.push_back(std::move(icon));
			}
			logger::info("Loaded {}/{} menu icons, {} of them the theme's", iconsLoaded, a_sources.size(), iconsThemed);
			return icons;
		}

		/** @brief False, and nothing changes, when no icon was read. */
		bool InstallIcons(const std::vector<IconDefinition>& a_defs, std::vector<LoadedIcon> a_icons)
		{
			if (std::ranges::none_of(a_icons, [](const LoadedIcon& a_icon) { return a_icon.texture != nullptr; }))
				return false;
			GetIcons().ReleaseAll();
			for (size_t i = 0; i < a_defs.size() && i < a_icons.size(); ++i) {
				if (!a_icons[i].texture)
					continue;
				*a_defs[i].texture = a_icons[i].texture.detach();
				*a_defs[i].size = a_icons[i].size;
			}
			return true;
		}
	}  // namespace

	void UpdateReload(Menu& menu)
	{
		// Never destroyed: an icon not taken yet may outlive the device.
		static auto* read = new Util::FileRead<std::vector<LoadedIcon>>();
		if (auto icons = read->Take(); icons && !InstallIcons(GetIconDefinitions(&menu), std::move(*icons)))
			logger::warn("The menu keeps its icons: none of the new ones could be read");
		// One read at a time, so the icons also follow a setting that changes every frame.
		if (PendingReload() && !read->Pending() && globals::d3d::device) {
			PendingReload() = false;
			read->Start(Util::MenuFiles(), [sources = GetIconSources(menu, GetIconDefinitions(&menu))] { return ReadIcons(sources); });
		}
	}

	bool InitializeMenuIcons(Menu* menu)
	{
		if (!menu) {
			logger::warn("InitializeMenuIcons: Menu pointer is null");
			return false;
		}
		if (!globals::d3d::device) {
			logger::warn("InitializeMenuIcons: D3D device is null");
			return false;
		}
		const auto iconDefs = GetIconDefinitions(menu);
		return InstallIcons(iconDefs, ReadIcons(GetIconSources(*menu, iconDefs)));
	}
}
