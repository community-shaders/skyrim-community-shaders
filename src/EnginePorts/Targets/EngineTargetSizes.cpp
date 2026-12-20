/**
* @brief The sizes the engine gives its targets: the INI values it reads, the noise volume's shape, the extents that follow the
* screen (SizesFor) and their check against the engine's own set (CheckSizes), and native resizes (Resize), which size the targets
* without running the engine's set.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EnginePorts/Targets/EngineTargetSetInternal.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		std::uint32_t IniInteger(const char* a_name)
		{
			auto* const settings = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniSettingCollection);
			RE::Setting* found = settings ? settings->GetSetting(a_name) : nullptr;
			if (!found) {
				if (auto* const prefs = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniPrefSettingCollection))
					found = prefs->GetSetting(a_name);
			}
			return found ? static_cast<std::uint32_t>((std::max)(found->GetInteger(), 0)) : 0u;
		}

		/** @brief The noise volume, as the engine makes it when volumetric lighting first renders (R8_UNORM at the INI's size). */
		Shape NoiseShape()
		{
			return { IniInteger("iVolumetricLightingNoiseTextureWidth:Display"), IniInteger("iVolumetricLightingNoiseTextureHeight:Display"),
				IniInteger("iVolumetricLightingNoiseTextureDepth:Display"), 1, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				false, false, true };
		}
	}

	namespace
	{
		// --- The engine's sizes for a screen (native resizes) ---

		/**
		* @brief The extents BSShaderRenderTargets::Create (SE 100458, AE 107175) gives the targets whose size follows the screen, for a
		* screen of a_screen. Native resizes take them from here instead of running the engine's set again; DeclareSet checks them
		* against the engine at several sizes (CheckSizes). A target whose size is fixed (512 squares, shadow maps, the lens flare
		* row) is not listed. Only the extent changes between sets; formats and flags stay the first set's.
		*/
		struct ScreenSizes
		{
			std::array<Extent2D, kColourSlots> colours{};  // 0x0: not listed
			std::array<Extent2D, kDepthSlots> depths{};
			std::uint32_t saoLevels = 0;  // kSAO_CAMERAZ's mip views (the engine's level count, SE 528105, AE 415050)
		};

		/** @brief How many binary digits a_value has: the engine's loop that counts doublings while they stay at or below it. */
		std::uint32_t BitLength(std::uint32_t a_value) { return static_cast<std::uint32_t>(std::bit_width(a_value)); }

		/**
		* @brief A listed extent with each side at least 1. The engine's divisions give 0 on a side shorter than the divisor (a client
		* 2 pixels tall makes the quarter targets 0 high), and a texture cannot be made with a 0 side.
		*/
		Extent2D AtLeastOne(std::uint32_t a_width, std::uint32_t a_height) { return { (std::max)(a_width, 1u), (std::max)(a_height, 1u) }; }

		/**
		* @brief a_screen is a client area, each side at least 1 (NoteWindowResize skips an empty one). Every listed extent has both sides
		* at least 1, which the engine's own set gives at every size it can draw at: CheckSizes compares at sizes where no side divides
		* to 0.
		*/
		ScreenSizes SizesFor(const Extent2D& a_screen, const SetState::SizeSettings& a_settings)
		{
			const std::uint32_t w = (std::max)(a_screen.width, 1u), h = (std::max)(a_screen.height, 1u);
			ScreenSizes sizes;
			auto& c = sizes.colours;
			const Extent2D full{ w, h }, half = AtLeastOne(w >> 1, h >> 1), quarter = AtLeastOne(w >> 2, h >> 2);
			for (const auto i : { RT::kMAIN, RT::kMAIN_COPY, RT::kMAIN_ONLY_ALPHA, RT::kNORMAL_TAAMASK_SSRMASK, RT::kNORMAL_TAAMASK_SSRMASK_SWAP, RT::kMOTION_VECTOR,
					 RT::kREFRACTION_NORMALS, RT::kMENUBG, RT::kGETHIT_BUFFER, RT::kGETHIT_BLURSWAP, RT::kIMAGESPACE_TEMP_COPY, RT::kIMAGESPACE_TEMP_COPY2,
					 RT::kIMAGESPACE_VOLUMETRIC_LIGHTING, RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS, RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_COPY, RT::kSAO,
					 RT::kSAO_RAWAO, RT::kSAO_RAWAO_PREVIOUS, RT::kSAO_TEMP_BLUR, RT::kINDIRECT, RT::kRAWINDIRECT, RT::kRAWINDIRECT_PREVIOUS, RT::kRAWINDIRECT_SWAP,
					 RT::kSAO_CAMERAZ, RT::kSCREENSHOT, RT::kTEMPORAL_AA_ACCUMULATION_1, RT::kTEMPORAL_AA_ACCUMULATION_2, RT::kTEMPORAL_AA_UI_ACCUMULATION_1,
					 RT::kTEMPORAL_AA_UI_ACCUMULATION_2, RT::kTEMPORAL_AA_MASK, RT::kTEMPORAL_AA_WATER_1, RT::kTEMPORAL_AA_WATER_2, RT::kRAW_WATER, RT::kWATER_1,
					 RT::kWATER_2, RT::kSNOW_SPECALPHA, RT::kSNOW_SWAP })
				c[i] = full;
			for (const auto i : { RT::kUNDERWATER_MASK, RT::kLOCAL_MAP, RT::kLOCAL_MAP_SWAP, RT::kSAO_DOWNSCALED, RT::kSAO_RAWAO_DOWNSCALED, RT::kSAO_RAWAO_PREVIOUS_DOWNSCALED,
					 RT::kSAO_TEMP_BLUR_DOWNSCALED, RT::kINDIRECT_DOWNSCALED, RT::kRAWINDIRECT_DOWNSCALED, RT::kRAWINDIRECT_PREVIOUS_DOWNSCALED,
					 RT::kVOLUMETRIC_LIGHTING_HALF_RES, RT::kVOLUMETRIC_LIGHTING_BLUR_HALF_RES })
				c[i] = half;
			for (const auto i : { RT::kHDR_BLURSWAP, RT::kLDR_BLURSWAP, RT::kHDR_BLOOM, RT::kLDR_DOWNSAMPLE0, RT::kVOLUMETRIC_LIGHTING_QUARTER_RES,
					 RT::kVOLUMETRIC_LIGHTING_BLUR_QUARTER_RES, RT::kIBLENSFLARES_LIGHTS_FILTER, RT::kIBLENSFLARES_DOWNSAMPLE_4X_4X_PING,
					 RT::kIBLENSFLARES_DOWNSAMPLE_4X_4X_PONG })
				c[i] = quarter;
			// iShadowMaskQuarter 0 makes no shadow mask: the slot stays unlisted.
			if (a_settings.shadowMaskQuarter)
				c[RT::kSHADOW_MASK] = AtLeastOne(a_settings.shadowMaskQuarter * w >> 2, a_settings.shadowMaskQuarter * h >> 2);
			const Extent2D reflection = AtLeastOne(w / a_settings.reflectionDivider, h / a_settings.reflectionDivider);
			for (const auto i : { RT::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, RT::kSSR, RT::kSSR_RAW, RT::kSSR_BLURRED0 })
				c[i] = reflection;
			for (std::uint32_t i = RT::kIBLENSFLARES_DOWNSAMPLE_16X_4Y_PING; i <= RT::kIBLENSFLARES_DOWNSAMPLE_16X_4Y_BLUR_SWAP; ++i)
				c[i] = AtLeastOne(w >> 4, h >> 2);
			for (std::uint32_t i = RT::kIBLENSFLARES_DOWNSAMPLE_32X_4Y_PING; i <= RT::kIBLENSFLARES_DOWNSAMPLE_32X_4Y_BLUR_SWAP; ++i)
				c[i] = AtLeastOne(w >> 5, h >> 2);
			for (std::uint32_t i = RT::kIBLENSFLARES_DOWNSAMPLE_16X_16X_PING; i <= RT::kIBLENSFLARES_DOWNSAMPLE_16X_16X_SWAP; ++i)
				c[i] = AtLeastOne(w >> 4, h >> 4);
			for (std::uint32_t i = RT::kBOOK_TEXT_0; i <= RT::kBOOK_TEXT_3; ++i)
				c[i] = { h, h };
			// The save screenshot takes the wide INI size for a screen wider than 4:3.
			c[RT::kSAVE_GAME_SCREENSHOT] = static_cast<float>(h) / static_cast<float>(w) < 0.75f ? a_settings.screenshotWide : a_settings.screenshot;
			// kSAO_CAMERAZ's mip views: one per binary digit of the larger side, at most 12; a side that shifts to 0 stays 1.
			sizes.saoLevels = (std::min)((std::max)(BitLength(w), BitLength(h)), kSaoMipCount);
			for (std::uint32_t level = 0; level < sizes.saoLevels; ++level)
				c[kSaoMipFirst + level] = { (std::max)(w >> level, 1u), (std::max)(h >> level, 1u) };
			// The luminance chain: a quarter (rounded up, at least 2) per step while a side is above 2. The 2x2 step also makes the
			// target two on, and after the chain the next target and the one two on are 1x1. The third step sizes depth target 5.
			std::uint32_t target = kLuminanceFirst, cw = w, ch = h;
			while (cw > 2 || ch > 2) {
				cw = (std::max)((cw + 3) >> 2, 2u);
				ch = (std::max)((ch + 3) >> 2, 2u);
				if (target + 3 > kLuminanceLast)
					RenderGraph::Fatal("engine targets", fmt::format("a {}x{} screen's luminance chain runs past {}", w, h, ColourName(kLuminanceLast)));
				c[target] = { cw, ch };
				if (cw == 2 && ch == 2)
					c[target + 2] = { 2, 2 };
				if (target == kLuminanceFirst + 2)
					sizes.depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kDECAL_OCCLUSION] = { cw, ch };
				++target;
			}
			c[target] = { 1, 1 };
			c[target + 2] = { 1, 1 };
			for (const auto i : { RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY, RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY })
				sizes.depths[i] = full;
			sizes.depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kBOOK_TEXT] = { h, h };
			// Sizes another plugin changed in the engine's set (CheckSizes learned them) replace the stock ones.
			for (std::uint32_t i = 0; i < kColourSlots; ++i)
				if (const auto& rule = a_settings.colourRules[i]; rule.learned)
					c[i] = AtLeastOne(rule.width.For(w), rule.height.For(h));
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				if (const auto& rule = a_settings.depthRules[i]; rule.learned)
					sizes.depths[i] = AtLeastOne(rule.width.For(w), rule.height.For(h));
			return sizes;
		}
	}

	namespace detail
	{
		// Main thread, inside DeclareSet only, before any render thread runs.
		ProbeSet* g_probe = nullptr;

		/** @brief The INI values SizesFor reads. */
		SetState::SizeSettings ReadSizeSettings()
		{
			SetState::SizeSettings settings;
			settings.shadowMaskQuarter = IniInteger("iShadowMaskQuarter:Display");
			settings.reflectionDivider = IniInteger("iReflectionResolutionDivider:Display");
			settings.screenshot = { IniInteger("iSaveGameScreenShotWidth:Display"), IniInteger("iSaveGameScreenShotHeight:Display") };
			// The engine's own spelling.
			settings.screenshotWide = { IniInteger("iSaveGameScreenShotWidthWS:Display"), IniInteger("iSaveGameScreenShotHeighWSt:Display") };
			if (!settings.reflectionDivider)
				RenderGraph::Fatal("engine targets", "iReflectionResolutionDivider:Display is 0 or unreadable, so the engine's reflection targets have no size");
			return settings;
		}
	}

	namespace
	{
		/** @brief One run of the engine's set: the screen it ran at and the sizes it made. */
		struct Sample
		{
			Extent2D screen;
			ProbeSet made;
		};

		/** @brief One axis's rule that gives every sample's size from its screen side: a right shift of up to 5, or a fixed size. */
		std::optional<AxisRule> FitAxis(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_sides)
		{
			for (std::uint32_t shift = 0; shift <= 5; ++shift)
				if (std::ranges::all_of(a_sides, [&](const auto& a_side) { return (a_side.first >> shift) == a_side.second; }))
					return AxisRule{ false, shift };
			if (std::ranges::all_of(a_sides, [&](const auto& a_side) { return a_side.second == a_sides.front().second; }))
				return AxisRule{ true, a_sides.front().second };
			return std::nullopt;
		}

		/**
		* @brief A rule for a target the engine made in every sample, when one fits both axes of all of them. a_extent picks the
		* target's size out of a sample.
		*/
		template <class Pick>
		std::optional<SizeRule> FitRule(const std::vector<Sample>& a_samples, Pick a_extent)
		{
			std::vector<std::pair<std::uint32_t, std::uint32_t>> widths, heights;
			for (const auto& sample : a_samples) {
				const Extent2D made = a_extent(sample.made);
				if (!made.width)
					return std::nullopt;
				widths.emplace_back(sample.screen.width, made.width);
				heights.emplace_back(sample.screen.height, made.height);
			}
			const auto width = FitAxis(widths), height = FitAxis(heights);
			if (!width || !height)
				return std::nullopt;
			return SizeRule{ true, *width, *height };
		}

		std::string AxisText(const AxisRule& a_rule, const char* a_side)
		{
			return a_rule.fixed ? std::to_string(a_rule.value) : a_rule.value ? fmt::format("{}/{}", a_side, 1u << a_rule.value) : std::string(a_side);
		}

		/**
		* @brief The differences between SizesFor and what one run of the engine's set made (a_made), as text. A listed target the engine
		* sized otherwise; an unlisted one whose size differs from the first set's (a_first), so it follows the screen after all; a listed
		* chain or mip target the engine did not make. Other listed targets the engine did not make depend on INI switches, not the screen.
		*/
		std::string SizeDifferences(const ScreenSizes& a_sizes, const ProbeSet& a_made, const ProbeSet& a_first, const Extent2D& a_screen)
		{
			std::string differences;
			const auto note = [&](const std::string& a_name, const Extent2D& a_port, const Extent2D& a_engine) {
				differences += fmt::format("{}{} {}x{} (the engine's {}x{})", differences.empty() ? "" : ", ", a_name, a_port.width, a_port.height, a_engine.width, a_engine.height);
			};
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				const auto& port = a_sizes.colours[i];
				const auto& engine = a_made.colours[i];
				const bool screenMade = (i >= kLuminanceFirst && i <= kLuminanceLast) || (i >= kSaoMipFirst && i < kSaoMipFirst + kSaoMipCount);
				if (engine.width ? (port.width ? !(port == engine) : !(engine == a_first.colours[i])) : port.width && screenMade)
					note(ColourName(i), port, engine);
			}
			for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
				const auto& port = a_sizes.depths[i];
				const auto& engine = a_made.depths[i];
				if (engine.width && (port.width ? !(port == engine) : !(engine == a_first.depths[i])))
					note(DepthName(i), port, engine);
			}
			return differences.empty() ? std::string{} : fmt::format("at {}x{}: {}", a_screen.width, a_screen.height, differences);
		}
	}

	namespace detail
	{
		/**
		* @brief Native, at DeclareSet: SizesFor must give what the engine's set gives. The first set is checked as made; then the engine's
		* set runs again at other sizes with the create detours only recording (Probing), and the screen size, the level count and the
		* render target manager's property tables are put back. A target sized otherwise by one rule at every size (another plugin's
		* change) gets that rule; any other difference is fatal, naming the targets. Main thread, before the render thread starts.
		*/
		void CheckSizes(const Extent2D& a_first)
		{
			auto& state = Set();
			ProbeSet first;
			for (std::uint32_t i = 0; i < kColourSlots; ++i)
				if (state.colours[i].made)
					first.colours[i] = { state.colours[i].props.width, state.colours[i].props.height };
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				if (state.depths[i].known)
					first.depths[i] = { state.depths[i].props.width, state.depths[i].props.height };
			std::vector<Sample> samples{ { a_first, first } };
			auto* graphics = CS_ENGINE_READ(GraphicsState, RecordTime, RE::BSGraphics::State::GetSingleton());
			auto& levels = *REL::Relocation<std::uint32_t*>{ REL::RelocationID(528105, 415050) }.get();
			const std::uint32_t savedWidth = graphics->screenWidth, savedHeight = graphics->screenHeight, savedLevels = levels;
			// The render target manager keeps each target's properties as its create wrapper got them (image-space effects size
			// their passes from them): the colour, depth and cubemap tables, 114 colour targets on SE and 116 on AE. The manager is the
			// global itself (CommonLib's GetSingleton reads it as a pointer).
			auto* manager = reinterpret_cast<std::byte*>(REL::RelocationID(524970, 411451).address());
			std::vector<std::byte> savedManager(manager, manager + REL::Relocate<std::size_t>(0xD44, 0xD7C));
			static REL::Relocation<void (*)()> createSet{ REL::RelocationID(100458, 107175) };
			for (const Extent2D probe : { Extent2D{ 1280, 720 }, Extent2D{ 1366, 768 }, Extent2D{ 1024, 768 }, Extent2D{ 2560, 1080 }, Extent2D{ 3840, 2160 }, Extent2D{ 801, 451 } }) {
				ProbeSet made;
				graphics->screenWidth = probe.width;
				graphics->screenHeight = probe.height;
				g_probe = &made;
				createSet();
				g_probe = nullptr;
				samples.push_back({ probe, made });
			}
			graphics->screenWidth = savedWidth;
			graphics->screenHeight = savedHeight;
			levels = savedLevels;
			std::ranges::copy(savedManager, manager);
			// A target the stock rules size unlike the engine's set, in a way one rule explains at every size, is one another plugin
			// resizes (HDLocalMap's full-size local map): native resizes follow the engine's set for it.
			const auto differs = [&](const Sample& a_sample) { return SizeDifferences(SizesFor(a_sample.screen, state.sizeSettings), a_sample.made, first, a_sample.screen); };
			std::string learned;
			const auto learn = [&](SizeRule& a_slot, std::optional<SizeRule> a_rule, const std::string& a_name) {
				if (!a_rule)
					return;
				a_slot = *a_rule;
				learned += fmt::format("{}{} {}x{}", learned.empty() ? "" : ", ", a_name, AxisText(a_rule->width, "width"), AxisText(a_rule->height, "height"));
			};
			if (std::ranges::any_of(samples, [&](const Sample& a_sample) { return !differs(a_sample).empty(); })) {
				for (std::uint32_t i = 0; i < kColourSlots; ++i) {
					const auto stock = [&](const Sample& a_sample) { return SizesFor(a_sample.screen, state.sizeSettings).colours[i]; };
					if (std::ranges::any_of(samples, [&](const Sample& a_sample) { return a_sample.made.colours[i].width && !(stock(a_sample) == a_sample.made.colours[i]) && (stock(a_sample).width || !(a_sample.made.colours[i] == first.colours[i])); }))
						learn(state.sizeSettings.colourRules[i], FitRule(samples, [i](const ProbeSet& a_set) { return a_set.colours[i]; }), ColourName(i));
				}
				for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
					const auto stock = [&](const Sample& a_sample) { return SizesFor(a_sample.screen, state.sizeSettings).depths[i]; };
					if (std::ranges::any_of(samples, [&](const Sample& a_sample) { return a_sample.made.depths[i].width && !(stock(a_sample) == a_sample.made.depths[i]) && (stock(a_sample).width || !(a_sample.made.depths[i] == first.depths[i])); }))
						learn(state.sizeSettings.depthRules[i], FitRule(samples, [i](const ProbeSet& a_set) { return a_set.depths[i]; }), DepthName(i));
				}
			}
			if (!learned.empty())
				logger::warn("[ORG] engine target set: the engine's set sizes targets unlike the stock engine (another plugin changes them); native resizes follow it: {}", learned);
			std::string differences;
			for (const auto& sample : samples)
				if (auto found = differs(sample); !found.empty())
					differences += (differences.empty() ? "" : "; ") + found;
			if (!differences.empty())
				RenderGraph::Fatal("engine targets", fmt::format("native resizes size the engine's targets differently from BSShaderRenderTargets::Create, {}", differences));
			logger::info("[ORG] engine target set: native resizes size the targets as the engine's set does (checked at {}x{} and 6 more sizes)", a_first.width, a_first.height);
		}
	}

	namespace
	{
		/**
		* @brief Makes a mip-generating target, or a view of one's mip, from its record's properties: Renderer::CreateRenderTarget's own
		* work (SE 75467, AE 77253) for the engine's own targets, on the engine's device. Render owner, at a native resize. Fatal on failure.
		*/
		void MakeEngineOwned(std::uint32_t a_index)
		{
			const auto& props = Set().colours[a_index].props;
			auto& data = ColourData(a_index);
			auto* device = Device();
			const auto format = static_cast<DXGI_FORMAT>(props.format.underlying());
			const auto name = ColourName(a_index);
			const auto check = [&](HRESULT a_result, const char* a_what) {
				if (FAILED(a_result))
					RenderGraph::Fatal("engine targets", fmt::format("{}'s {} could not be made at {}x{} (0x{:08X})", name, a_what, props.width, props.height, static_cast<std::uint32_t>(a_result)));
			};
			if (props.mipLevel == -1) {
				D3D11_TEXTURE2D_DESC desc{ props.width, props.height, props.allowMipGeneration ? 0u : 1u, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
					D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (props.supportUnorderedAccess ? static_cast<UINT>(D3D11_BIND_UNORDERED_ACCESS) : 0u), 0,
					props.allowMipGeneration ? static_cast<UINT>(D3D11_RESOURCE_MISC_GENERATE_MIPS) : 0u };
				check(device->CreateTexture2D(&desc, nullptr, REX::W32::AsReal(&data.texture)), "texture");
				Util::SetResourceName(REX::W32::AsReal(data.texture), "%s", name.c_str());
				check(device->CreateRenderTargetView(REX::W32::AsReal(data.texture), nullptr, REX::W32::AsReal(&data.RTV)), "RTV");
				check(device->CreateShaderResourceView(REX::W32::AsReal(data.texture), nullptr, REX::W32::AsReal(&data.SRV)), "SRV");
				if (props.copyable) {
					desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					check(device->CreateTexture2D(&desc, nullptr, REX::W32::AsReal(&data.textureCopy)), "copy");
					Util::SetResourceName(REX::W32::AsReal(data.textureCopy), "%s Copy", name.c_str());
					check(device->CreateShaderResourceView(REX::W32::AsReal(data.textureCopy), nullptr, REX::W32::AsReal(&data.SRVCopy)), "copy SRV");
				}
				if (props.supportUnorderedAccess) {
					D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ format, D3D11_UAV_DIMENSION_TEXTURE2D };
					check(device->CreateUnorderedAccessView(REX::W32::AsReal(data.texture), &uav, REX::W32::AsReal(&data.UAV)), "UAV");
				}
				return;
			}
			auto* source = REX::W32::AsReal(ColourData(props.textureTarget).texture);
			const auto level = static_cast<UINT>(props.mipLevel);
			D3D11_RENDER_TARGET_VIEW_DESC rtv{ format, D3D11_RTV_DIMENSION_TEXTURE2D };
			rtv.Texture2D.MipSlice = level;
			check(device->CreateRenderTargetView(source, &rtv, REX::W32::AsReal(&data.RTV)), "RTV");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{ format, D3D11_SRV_DIMENSION_TEXTURE2D };
			srv.Texture2D = { level, 1 };
			check(device->CreateShaderResourceView(source, &srv, REX::W32::AsReal(&data.SRV)), "SRV");
			if (props.supportUnorderedAccess) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ format, D3D11_UAV_DIMENSION_TEXTURE2D };
				uav.Texture2D.MipSlice = level;
				check(device->CreateUnorderedAccessView(source, &uav, REX::W32::AsReal(&data.UAV)), "UAV");
			}
		}
	}

	bool Probing()
	{
		return g_probe != nullptr;
	}

	bool Resize(std::uint32_t a_width, std::uint32_t a_height)
	{
		auto& state = Set();
		if (!g_declared.load(std::memory_order_acquire) || !Native::Active() || (state.wanted.width == a_width && state.wanted.height == a_height))
			return false;
		const Extent2D display{ a_width, a_height };
		const auto sizes = SizesFor(display, state.sizeSettings);
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			const auto& size = sizes.colours[i];
			auto& record = state.colours[i];
			if (!size.width)
				continue;
			// The chain and the mips grow with the screen: AddChainTargets declared their later steps, which the engine makes from here.
			// Other targets the first set did not make are planned ones, sized by their plan.
			if (!record.made) {
				if ((i < kLuminanceFirst || i > kLuminanceLast) && (i < kSaoMipFirst || i >= kSaoMipFirst + sizes.saoLevels))
					continue;
				if (record.mode == Mode::Unknown)
					RenderGraph::Fatal("engine targets", LaterSetTarget(ColourName(i)) + fmt::format(" (a {}x{} screen)", a_width, a_height));
				record.made = true;
			}
			record.props.width = size.width;
			record.props.height = size.height;
		}
		for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
			if (const auto& size = sizes.depths[i]; size.width && state.depths[i].known) {
				state.depths[i].props.width = size.width;
				state.depths[i].props.height = size.height;
			}
		}
		// The render target manager (the global itself) keeps the properties its create wrappers got, and the image-space ports size
		// their passes from them, so they take the new sizes as at the engine's resize. Index 0 is kFRAMEBUFFER's, which the game
		// thread writes (RenderThread::NoteWindowResize). The depth table follows the colour one (114 colour targets on SE, 116 on AE).
		auto* manager = reinterpret_cast<std::byte*>(REL::RelocationID(524970, 411451).address());
		const std::uint32_t managerColours = REL::Relocate(0xC78u, 0xCB0u) / static_cast<std::uint32_t>(sizeof(RenderTargetProperties));
		for (std::uint32_t i = 1; i < managerColours; ++i)
			if (state.colours[i].made && sizes.colours[i].width)
				std::memcpy(manager + i * sizeof(RenderTargetProperties), &state.colours[i].props, sizeof(RenderTargetProperties));
		for (std::uint32_t i = 0; i < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL; ++i)
			if (state.depths[i].known && sizes.depths[i].width)
				std::memcpy(manager + REL::Relocate(0xC78u, 0xCB0u) + i * sizeof(DepthStencilTargetProperties), &state.depths[i].props, sizeof(DepthStencilTargetProperties));
		// The engine's own targets are its D3D11 objects, made again now, as the engine made them at its resize: the mip views
		// released first, then the source, then the views of the levels this size has (SAO reads that count).
		std::uint32_t remade = 0;
		for (std::uint32_t i = 0; i < kColourSlots; ++i)
			if (state.colours[i].mode == Mode::EngineOwned && state.colours[i].props.mipLevel != -1)
				ReleaseEngineColour(ColourData(i), true);
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			if (state.colours[i].mode == Mode::EngineOwned && state.colours[i].props.mipLevel == -1) {
				ReleaseEngineColour(ColourData(i), false);
				MakeEngineOwned(i);
				++remade;
			}
		}
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			const auto& record = state.colours[i];
			const bool level = i < kSaoMipFirst || i >= kSaoMipFirst + kSaoMipCount || i < kSaoMipFirst + sizes.saoLevels;
			if (record.mode == Mode::EngineOwned && record.props.mipLevel != -1 && level) {
				MakeEngineOwned(i);
				++remade;
			}
		}
		REL::Relocation<std::uint32_t*>{ REL::RelocationID(528105, 415050) }.get()[0] = sizes.saoLevels;
		state.wanted = { a_width, a_height, { a_width, a_height } };
		RaiseShapeVariables(BuildTable(display), display);
		ImageSpace::OnTargetsResized();
		logger::info("[ORG] engine target set: native resize to {}x{}: shapes raised for the next revision, {} of the engine's own targets made again", a_width, a_height, remade);
		return true;
	}

	ShapeTable WorldShapes(const ShapeTable& a_recorded, std::array<std::uint32_t, 2> a_display, std::array<std::uint32_t, 2> a_render)
	{
		if (!Frame::Vars::WorldAtRender() || !a_render[0] || !a_render[1] || !a_display[0] || !a_display[1] ||
			(a_render[0] == a_display[0] && a_render[1] == a_display[1]))
			return a_recorded;
		// The world's targets: those the world passes draw or sample before the upscale. The post chain, the menus and the UI keep
		// theirs at the display size. The sizes are the engine's own for a screen of the render size, so the half, quarter and
		// reflection targets keep their proportions.
		static constexpr std::array kWorldColours{ RT::kMAIN, RT::kMAIN_COPY, RT::kMAIN_ONLY_ALPHA, RT::kNORMAL_TAAMASK_SSRMASK, RT::kNORMAL_TAAMASK_SSRMASK_SWAP,
			RT::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, RT::kMOTION_VECTOR, RT::kREFRACTION_NORMALS, RT::kIMAGESPACE_VOLUMETRIC_LIGHTING,
			RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS, RT::kIMAGESPACE_VOLUMETRIC_LIGHTING_COPY, RT::kVOLUMETRIC_LIGHTING_HALF_RES,
			RT::kVOLUMETRIC_LIGHTING_BLUR_HALF_RES, RT::kVOLUMETRIC_LIGHTING_QUARTER_RES, RT::kVOLUMETRIC_LIGHTING_BLUR_QUARTER_RES, RT::kSAO, RT::kSAO_RAWAO,
			RT::kSAO_RAWAO_PREVIOUS, RT::kSAO_TEMP_BLUR, RT::kSAO_DOWNSCALED, RT::kSAO_RAWAO_DOWNSCALED, RT::kSAO_RAWAO_PREVIOUS_DOWNSCALED,
			RT::kSAO_TEMP_BLUR_DOWNSCALED, RT::kINDIRECT, RT::kRAWINDIRECT, RT::kRAWINDIRECT_PREVIOUS, RT::kRAWINDIRECT_SWAP, RT::kINDIRECT_DOWNSCALED,
			RT::kRAWINDIRECT_DOWNSCALED, RT::kRAWINDIRECT_PREVIOUS_DOWNSCALED, RT::kTEMPORAL_AA_MASK, RT::kTEMPORAL_AA_WATER_1, RT::kTEMPORAL_AA_WATER_2,
			RT::kRAW_WATER, RT::kWATER_1, RT::kWATER_2, RT::kSNOW_SPECALPHA, RT::kSNOW_SWAP, RT::kSHADOW_MASK, RT::kSSR, RT::kSSR_RAW, RT::kSSR_BLURRED0,
			RT::kUNDERWATER_MASK };
		static constexpr std::array kWorldDepths{ RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY,
			RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY };
		const auto& settings = detail::Set().sizeSettings;
		const auto atDisplay = SizesFor({ a_display[0], a_display[1] }, settings);
		const auto atRender = SizesFor({ a_render[0], a_render[1] }, settings);
		auto table = a_recorded;
		// A target the engine never made (width 0) stays unmade. One made at the engine's own size for the display takes its size for
		// the render size; one CS or another plugin sized otherwise (the G-buffer's full-size _DOWNSCALED targets) scales with the
		// screen, rounded up.
		const auto scale = [](std::uint32_t a_size, std::uint32_t a_from, std::uint32_t a_to) {
			const auto scaled = (static_cast<std::uint64_t>(a_size) * a_to + a_from - 1) / a_from;
			return static_cast<std::uint32_t>((std::max<std::uint64_t>)(scaled, 1));
		};
		const auto resize = [&](Shape& a_shape, const Extent2D& a_stock, const Extent2D& a_size) {
			if (!a_shape.width)
				return;
			if (a_stock.width == a_shape.width && a_stock.height == a_shape.height && a_size.width) {
				a_shape.width = a_size.width;
				a_shape.height = a_size.height;
				return;
			}
			a_shape.width = scale(a_shape.width, a_display[0], a_render[0]);
			a_shape.height = scale(a_shape.height, a_display[1], a_render[1]);
		};
		for (const auto i : kWorldColours)
			resize(table.colours[i], atDisplay.colours[i], atRender.colours[i]);
		for (const auto i : kWorldDepths)
			resize(table.depths[i], atDisplay.depths[i], atRender.depths[i]);
		// The camera depth and its mip views take the render size, scaled up as NativeCameraZExtent does.
		const auto camera = NativeCameraZExtent(a_render[0], a_render[1]);
		for (std::uint32_t level = 0; level <= kSaoMipCount; ++level) {
			auto& shape = table.colours[level == kSaoMipCount ? kSaoCameraZ : kSaoMipFirst + level];
			const auto shift = level == kSaoMipCount ? 0u : level;
			if (!shape.width)
				continue;
			shape.width = (std::max)(camera[0] >> shift, 1u);
			shape.height = (std::max)(camera[1] >> shift, 1u);
		}
		return table;
	}

	std::array<std::uint32_t, 2> NativeCameraZExtent(std::uint32_t a_width, std::uint32_t a_height)
	{
		constexpr std::uint32_t kLongest = 1u << (kNativeCameraZLevels - 1);
		const std::uint32_t w = (std::max)(a_width, 1u), h = (std::max)(a_height, 1u);
		const std::uint32_t longest = (std::max)(w, h);
		if (longest >= kLongest)
			return { w, h };
		const auto scale = [&](std::uint32_t a_side) {
			return static_cast<std::uint32_t>((static_cast<std::uint64_t>(a_side) * kLongest + longest - 1) / longest);
		};
		return { scale(w), scale(h) };
	}
}
