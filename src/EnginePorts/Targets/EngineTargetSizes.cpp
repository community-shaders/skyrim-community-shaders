/** @brief The sizes the engine gives its targets, their check against the engine's own set, and native resizes. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		std::uint32_t IniInteger(const char* a_name)
		{
			auto* const settings = CS_ENGINE_READ(Ini, globals::game::iniSettingCollection);
			RE::Setting* found = settings ? settings->GetSetting(a_name) : nullptr;
			if (!found) {
				if (auto* const prefs = CS_ENGINE_READ(Ini, globals::game::iniPrefSettingCollection))
					found = prefs->GetSetting(a_name);
			}
			return found ? static_cast<std::uint32_t>((std::max)(found->GetInteger(), 0)) : 0u;
		}

		/** @brief The noise volume, as the engine makes it when volumetric lighting first renders. */
		Shape NoiseShape()
		{
			return { IniInteger("iVolumetricLightingNoiseTextureWidth:Display"), IniInteger("iVolumetricLightingNoiseTextureHeight:Display"),
				IniInteger("iVolumetricLightingNoiseTextureDepth:Display"), 1, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				false, false, true };
		}
	}

	namespace
	{
		/**
		 * @brief The extents BSShaderRenderTargets::Create (SE 100458, AE 107175) gives the targets whose size follows the screen. Native resizes take them
		 * from here, and DeclareSet checks them against the engine (CheckSizes).
		 */
		struct ScreenSizes
		{
			std::array<Extent2D, kColourSlots> colours{};  // 0x0: does not follow the screen
			std::array<Extent2D, kDepthSlots> depths{};
		};

		/** @brief The engine's divisions give 0 on a side shorter than the divisor, and a texture cannot have a 0 side. */
		Extent2D AtLeastOne(std::uint32_t a_width, std::uint32_t a_height) { return { (std::max)(a_width, 1u), (std::max)(a_height, 1u) }; }

		/** @brief As the engine's set, but every listed extent has both sides at least 1. */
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
			// 0 makes no shadow mask.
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
			// The save screenshot takes the wide size for a screen wider than 4:3.
			c[RT::kSAVE_GAME_SCREENSHOT] = static_cast<float>(h) / static_cast<float>(w) < 0.75f ? a_settings.screenshotWide : a_settings.screenshot;
			// One mip view per binary digit of the larger side.
			for (std::uint32_t level = 0; level < kSaoMipCount && (std::max)(w, h) >> level; ++level)
				c[kSaoMipFirst + level] = AtLeastOne(w >> level, h >> level);
			// The luminance chain: a quarter (rounded up, at least 2) per step while a side is above 2. The 2x2 step also makes the target two on, and after
			// the chain the next target and the one two on are 1x1. The third step sizes the decal occlusion depth.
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
			// Sizes another plugin changed in the engine's set.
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
		ProbeSet* g_probe = nullptr;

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
		/** @brief One run of the engine's set. */
		struct Sample
		{
			Extent2D screen;
			ProbeSet made;
		};

		/** @brief Whether the engine makes the target at some screen sizes only. */
		bool MadeByScreen(std::uint32_t a_colour)
		{
			return (a_colour >= kLuminanceFirst && a_colour <= kLuminanceLast) || (a_colour >= kSaoMipFirst && a_colour < kSaoMipFirst + kSaoMipCount);
		}

		/** @brief The rule that gives every sample's size from its screen side, or else the first sample's proportion to its screen. */
		AxisRule FitAxis(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& a_sides)
		{
			for (std::uint32_t shift = 0; shift <= 5; ++shift)
				if (std::ranges::all_of(a_sides, [&](const auto& a_side) { return (a_side.first >> shift) == a_side.second; }))
					return { AxisRule::Kind::Shift, shift };
			if (std::ranges::all_of(a_sides, [&](const auto& a_side) { return a_side.second == a_sides.front().second; }))
				return { AxisRule::Kind::Fixed, a_sides.front().second };
			return { AxisRule::Kind::Proportion, a_sides.front().second, (std::max)(a_sides.front().first, 1u) };
		}

		/** @brief Nothing for a target the engine did not make in every sample. a_extent picks the target's size out of a sample. */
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
			return SizeRule{ true, FitAxis(widths), FitAxis(heights) };
		}

		std::string AxisText(const AxisRule& a_rule, const char* a_side)
		{
			switch (a_rule.kind) {
			case AxisRule::Kind::Fixed:
				return std::to_string(a_rule.value);
			case AxisRule::Kind::Proportion:
				return fmt::format("{}*{}/{} (a guess: no rule gives every size)", a_side, a_rule.value, a_rule.screen);
			default:
				return a_rule.value ? fmt::format("{}/{}", a_side, 1u << a_rule.value) : std::string(a_side);
			}
		}

		/**
		 * @brief The differences between SizesFor and one run of the engine's set, as text: a listed target sized otherwise, an unlisted one that follows
		 * the screen after all, and a listed chain or mip target the engine did not make. (Others it did not make depend on INI switches.) A
		 * target with an estimated rule is not compared, since only a resize uses that.
		 */
		std::string SizeDifferences(const ScreenSizes& a_sizes, const SetState::SizeSettings& a_settings, const ProbeSet& a_made, const ProbeSet& a_first, const Extent2D& a_screen)
		{
			std::string differences;
			const auto compare = [&](const std::string& a_name, const SizeRule& a_rule, const Extent2D& a_port,
									 const Extent2D& a_engine, const Extent2D& a_atFirst, bool a_byScreen) {
				if (a_rule.Estimated())
					return;
				if (a_engine.width ? (a_port.width ? !(a_port == a_engine) : !(a_engine == a_atFirst)) : a_port.width && a_byScreen)
					differences += fmt::format("{}{} {}x{} (the engine's {}x{})", differences.empty() ? "" : ", ", a_name, a_port.width, a_port.height, a_engine.width, a_engine.height);
			};
			for (std::uint32_t i = 0; i < kColourSlots; ++i)
				compare(ColourName(i), a_settings.colourRules[i], a_sizes.colours[i], a_made.colours[i], a_first.colours[i], MadeByScreen(i));
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				compare(DepthName(i), a_settings.depthRules[i], a_sizes.depths[i], a_made.depths[i], a_first.depths[i], false);
			return differences.empty() ? std::string{} : fmt::format("at {}x{}: {}", a_screen.width, a_screen.height, differences);
		}
	}

	namespace detail
	{
		/**
		 * @brief SizesFor must give what the engine's set gives. The set runs again at other sizes with the create detours only recording, and what it
		 * changed is put back. A target sized otherwise (another plugin's change) gets a learned rule. Fatal for a luminance chain or camera depth
		 * mip that no rule gives, since their sizes depend on each other. Main thread, before the render thread starts.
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
			auto* graphics = CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton());
			auto& levels = *REL::Relocation<std::uint32_t*>{ REL::RelocationID(528105, 415050) }.get();  // the engine's SAO level count
			const std::uint32_t savedWidth = graphics->screenWidth, savedHeight = graphics->screenHeight, savedLevels = levels;
			// The render target manager keeps each target's properties as its create wrapper got them, which the engine's image-space effects size their
			// passes from: the colour, depth and cubemap tables. The manager is the global itself (CommonLib's GetSingleton reads it as a pointer).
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
			const auto differs = [&](const Sample& a_sample) { return SizeDifferences(SizesFor(a_sample.screen, state.sizeSettings), state.sizeSettings, a_sample.made, first, a_sample.screen); };
			// Whether the engine's set sizes a target unlike the stock rules, which means another plugin resizes it.
			const auto resized = [&](const auto& a_extent) {
				return std::ranges::any_of(samples, [&](const Sample& a_sample) {
					const Extent2D stock = a_extent(SizesFor(a_sample.screen, state.sizeSettings)), made = a_extent(a_sample.made);
					return made.width && !(stock == made) && (stock.width || !(made == a_extent(first)));
				});
			};
			std::string learned;
			const auto learn = [&](SizeRule& a_slot, std::optional<SizeRule> a_rule, const std::string& a_name) {
				if (!a_rule)
					return;
				a_slot = *a_rule;
				learned += fmt::format("{}{} {}x{}", learned.empty() ? "" : ", ", a_name, AxisText(a_rule->width, "width"), AxisText(a_rule->height, "height"));
			};
			if (std::ranges::any_of(samples, [&](const Sample& a_sample) { return !differs(a_sample).empty(); })) {
				for (std::uint32_t i = 0; i < kColourSlots; ++i) {
					const auto extent = [i](const auto& a_set) { return a_set.colours[i]; };
					if (resized(extent))
						if (const auto rule = FitRule(samples, extent); !rule || !rule->Estimated() || !MadeByScreen(i))
							learn(state.sizeSettings.colourRules[i], rule, ColourName(i));
				}
				for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
					const auto extent = [i](const auto& a_set) { return a_set.depths[i]; };
					if (resized(extent))
						learn(state.sizeSettings.depthRules[i], FitRule(samples, extent), DepthName(i));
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

	bool Probing() { return g_probe != nullptr; }

	bool Resize(std::uint32_t a_width, std::uint32_t a_height)
	{
		auto& state = Set();
		if (!g_declared.load(std::memory_order_acquire) || (state.wanted.width == a_width && state.wanted.height == a_height))
			return false;
		const Extent2D display{ a_width, a_height };
		const auto sizes = SizesFor(display, state.sizeSettings);
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			const auto& size = sizes.colours[i];
			auto& record = state.colours[i];
			if (!size.width)
				continue;
			// The chain and the mips grow with the screen, and AddChainTargets declared their later steps. Other targets the first set did not make are
			// planned ones, sized by their plan.
			if (!record.made) {
				if (!MadeByScreen(i))
					continue;
				if (record.mode == Mode::Unknown)
					RenderGraph::Fatal("engine targets", fmt::format("a {}x{} screen adds {}, which the engine's set did not make, so it has no declaration", a_width, a_height, ColourName(i)));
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
		// The render target manager's sizes, for other plugins. Index 0 is kFRAMEBUFFER's, which the game thread writes (RenderThread::NoteWindowResize).
		// The depth table follows the colour one (114 colour targets on SE, 116 on AE).
		auto* manager = reinterpret_cast<std::byte*>(REL::RelocationID(524970, 411451).address());
		const std::uint32_t managerColours = REL::Relocate(0xC78u, 0xCB0u) / static_cast<std::uint32_t>(sizeof(RenderTargetProperties));
		for (std::uint32_t i = 1; i < managerColours; ++i)
			if (state.colours[i].made && sizes.colours[i].width)
				std::memcpy(manager + i * sizeof(RenderTargetProperties), &state.colours[i].props, sizeof(RenderTargetProperties));
		for (std::uint32_t i = 0; i < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL; ++i)
			if (state.depths[i].known && sizes.depths[i].width)
				std::memcpy(manager + REL::Relocate(0xC78u, 0xCB0u) + i * sizeof(DepthStencilTargetProperties), &state.depths[i].props, sizeof(DepthStencilTargetProperties));
		state.wanted = { a_width, a_height, { a_width, a_height } };
		RaiseShapeVariables(BuildTable(display), display);
		ImageSpace::OnTargetsResized();
		logger::info("[ORG] engine target set: native resize to {}x{}: shapes raised for the next revision", a_width, a_height);
		return true;
	}

	/** @brief a_size * a_to / a_from, rounded up. */
	static std::uint32_t ScaleSide(std::uint32_t a_size, std::uint32_t a_from, std::uint32_t a_to)
	{
		return static_cast<std::uint32_t>((static_cast<std::uint64_t>(a_size) * a_to + a_from - 1) / a_from);
	}

	ShapeTable WorldShapes(const ShapeTable& a_recorded, std::array<std::uint32_t, 2> a_display, std::array<std::uint32_t, 2> a_render)
	{
		if (!a_render[0] || !a_render[1] || !a_display[0] || !a_display[1] || a_render == a_display)
			return a_recorded;
		// The targets the world passes draw or sample before the upscale. Their sizes are the engine's own for a screen of the render size, so the half,
		// quarter and reflection targets keep their proportions.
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
		// A target made at the engine's own size for the display takes its size for the render size. One CS or another plugin sized otherwise (the
		// G-buffer's full-size _DOWNSCALED targets) scales with the screen, rounded up.
		const auto resize = [&](Shape& a_shape, const Extent2D& a_stock, const Extent2D& a_size) {
			if (!a_shape.width)
				return;
			if (a_stock.width == a_shape.width && a_stock.height == a_shape.height && a_size.width) {
				a_shape.width = a_size.width;
				a_shape.height = a_size.height;
				return;
			}
			a_shape.width = (std::max)(ScaleSide(a_shape.width, a_display[0], a_render[0]), 1u);
			a_shape.height = (std::max)(ScaleSide(a_shape.height, a_display[1], a_render[1]), 1u);
		};
		for (const auto i : kWorldColours)
			resize(table.colours[i], atDisplay.colours[i], atRender.colours[i]);
		// A target planned at kMAIN's size takes kMAIN's new one. What the engine, or a plugin that changed its set, gives the slot doesn't count.
		const auto& plans = detail::Set().plans;
		const auto& main = table.colours[kMain];
		for (const auto i : kWorldColours)
			if (auto& shape = table.colours[i]; shape.width && plans[i] && plans[i]->mainSize) {
				shape.width = main.width;
				shape.height = main.height;
			}
		for (const auto i : kWorldDepths)
			resize(table.depths[i], atDisplay.depths[i], atRender.depths[i]);
		// Scaled up as NativeCameraZExtent does.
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
		return { ScaleSide(w, longest, kLongest), ScaleSide(h, longest, kLongest) };
	}
}
