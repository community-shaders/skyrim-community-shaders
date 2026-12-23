#include "OverlayRenderer.h"
#include "HomePageRenderer.h"
#include "ThemeManager.h"

#include <dxgi.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>
#include <unordered_map>
#include <unordered_set>

#include "CSEditor/EditorWindow.h"
#include "Feature.h"
#include "FeatureIssues.h"
#include "Features/Effects11/Editor/Effects11Editor.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/ORG/ORGFxRuntime.h"
#include "Features/RenderDoc.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/CursorLoader.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "Menu/FontAtlasState.h"
#include "Menu/HardwareCursor.h"
#include "Menu/ImGuiRenderer.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/SettingsTabRenderer.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/ProgramService.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/GameThread.h"
#include "Utils/Notifications.h"
#include "Utils/UISurface.h"
#include "Vram/DxvkMemory.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"
namespace
{
	std::unordered_map<ImGuiID, float> s_windowOverlapAlpha;

	/**
	* @brief Feature shader builds, sampled once per frame by TrackFeatureShaderBatch: D3D11's standalone compiles and, in the graph
	* modes, the graph's program builds. DCLF's pipeline precompile has its own bar.
	*/
	uint32_t s_featureShadersPending = 0;
	/** @brief Largest pending count since the queue last drained; the cache only tracks what is left. */
	uint32_t s_featureShaderBatchSize = 0;

	/** @brief Samples the standalone compile queue and the graph's program builds; must run every frame so a drained queue resets the batch. */
	void TrackFeatureShaderBatch()
	{
		s_featureShadersPending = globals::shaderCache->GetStandalonePending() + RenderGraph::Programs::PendingBuilds();
		s_featureShaderBatchSize = s_featureShadersPending ? (std::max)(s_featureShaderBatchSize, s_featureShadersPending) : 0;
	}

	/** @brief Full-width progress bar labelled "done/total (percent)". */
	void DrawCompileProgressBar(uint64_t completed, uint64_t total)
	{
		const float percent = (float)completed / (float)total;
		const auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", completed, total, 100 * percent);
		ImGui::ProgressBar(percent, ImVec2(0.0f, 0.0f), progressOverlay.c_str());
	}

	/**
	 * @brief Whether DCLF's play builds get a card: once a batch outlasts a moment, so a build or two in play does not flash it.
	 * Frames a load hold keeps off screen are not presented, so the card shows at loading screens and in play.
	 */
	bool ShowPlayPipelines(const DrawcallLimitFix::PlayPipelineProgress& a_progress)
	{
		constexpr double kShowAfterSeconds = 0.5;
		return a_progress.active && a_progress.total > 0 && a_progress.seconds >= kShowAfterSeconds;
	}

	constexpr ImGuiWindowFlags SKIP_WINDOW_FLAGS = ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove;
	constexpr const char* MAIN_WINDOW_PREFIX = "Community Shaders";

	bool IsMainWindow(ImGuiWindow* win) { return win->Name && strncmp(win->Name, MAIN_WINDOW_PREFIX, strlen(MAIN_WINDOW_PREFIX)) == 0; }

	/**
	 * @brief Keeps a status card from covering the menu: when the main menu window is displayed behind the card, the
	 * card is moved just behind it. Z-order follows the window wherever it is moved or undocked, unlike a fixed position.
	 */
	void KeepBehindMainWindow(ImGuiWindow* card)
	{
		ImGuiContext& g = *ImGui::GetCurrentContext();
		ImGuiWindow* menu = nullptr;
		int cardIndex = -1;
		int menuIndex = -1;
		for (int i = 0; i < g.Windows.Size; i++) {
			ImGuiWindow* win = g.Windows[i];
			if (win == card)
				cardIndex = i;
			else if (!menu && !win->ParentWindow && win->WasActive && IsMainWindow(win)) {
				menu = win;
				menuIndex = i;
			}
		}
		if (menu && cardIndex > menuIndex)
			ImGui::BringWindowToDisplayBehind(card, menu);
	}

	/**
	 * @brief Begins an auto-sized status window on the themed OverlayCard surface, kept behind the main menu.
	 * @param name ImGui window name.
	 * @param position Screen position of the pivot point.
	 * @param pivot Window anchor: (0, 0) is its top-left corner, (1, 0) its top-right.
	 * @param padding Window padding in pixels, already scaled.
	 * @return False when the window is collapsed or clipped; EndOverlaySurface must still be called.
	 */
	bool BeginOverlaySurface(const char* name, const ImVec2& position, const ImVec2& pivot, const ImVec2& padding, ImGuiWindowFlags extraFlags = 0)
	{
		using Constants = ThemeManager::Constants;
		ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
		ImGui::SetNextWindowBgAlpha(0.0f);  // The surface is drawn below
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetStyle().FrameRounding * Constants::TOAST_ROUNDING_SCALE);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		const bool visible = ImGui::Begin(name, nullptr,
			ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | extraFlags);
		KeepBehindMainWindow(ImGui::GetCurrentWindow());
		if (visible) {
			// Surface backing, drawn before the content. The card auto-sizes, so it uses last frame's rect.
			Util::Surface::Options surface;
			surface.rounding = ImGui::GetStyle().WindowRounding;
			const ImVec2 p0 = ImGui::GetWindowPos();
			const ImVec2 size = ImGui::GetWindowSize();
			Util::Surface::Draw(ImGui::GetWindowDrawList(), p0, ImVec2(p0.x + size.x, p0.y + size.y),
				Util::Surface::Role::OverlayCard, surface);
		}
		return visible;
	}

	/** @brief Ends the window begun by BeginOverlaySurface. */
	void EndOverlaySurface()
	{
		ImGui::End();
		ImGui::PopStyleVar(3);
	}

	/**
	 * @brief Begins the top-left status card, whose accent border and left stripe are drawn by EndOverlayCard.
	 * @return False when the window is collapsed or clipped; EndOverlayCard must still be called.
	 */
	bool BeginOverlayCard(const ImVec2& position)
	{
		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		return BeginOverlaySurface("ShaderCompilationInfo", position, ImVec2(0.0f, 0.0f),
			ImVec2((Constants::TOAST_PADDING_X + Constants::TOAST_STRIPE_WIDTH) * scale, Constants::TOAST_PADDING_Y * scale));
	}

	/** @brief Draws the card's thin accent border and left stripe, then ends the window begun by BeginOverlayCard. */
	void EndOverlayCard(const ImVec4& accentColor)
	{
		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p0 = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		const ImVec2 p1(p0.x + size.x, p0.y + size.y);
		const float rounding = ImGui::GetStyle().WindowRounding;
		const ImU32 accent = ImGui::ColorConvertFloat4ToU32(ImVec4(accentColor.x, accentColor.y, accentColor.z, Constants::TOAST_ACCENT_ALPHA));
		Util::Surface::DrawAccentFrame(draw, p0, p1, accent, rounding, Constants::TOAST_BORDER_THICKNESS * scale, Constants::TOAST_STRIPE_WIDTH * scale);
		EndOverlaySurface();
	}

	/** @brief One-line chip in the top-right corner, shown while RenderDoc is attached and its overlay is not hidden. */
	void DrawRenderDocChip()
	{
		if (!RenderDoc::GetSingleton()->ShouldShowOverlay())
			return;

		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		const float margin = Constants::OVERLAY_WINDOW_POSITION * scale;
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 topRight(viewport->WorkPos.x + viewport->WorkSize.x - margin, viewport->WorkPos.y + margin);
		const ImVec2 padding(Constants::OVERLAY_CHIP_PADDING_X * scale, Constants::OVERLAY_CHIP_PADDING_Y * scale);

		if (BeginOverlaySurface("RenderDocInfo", topRight, ImVec2(1.0f, 0.0f), padding,
				ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing)) {
			const float gap = Constants::ICON_LABEL_GAP * scale;
			ImGui::PushStyleColor(ImGuiCol_Text, Menu::GetSingleton()->GetTheme().StatusPalette.Warning);
			Icons::Text(Icons::TI(ICON_TI_APERTURE));
			ImGui::PopStyleColor();
			ImGui::SameLine(0.0f, gap);
			ImGui::TextUnformatted(T("feature.developer_tools.renderdoc", "RenderDoc"));
			ImGui::SameLine(0.0f, gap);
			ImGui::TextDisabled("%s", T("overlay.renderdoc_capture_hint", "F12 to capture"));
		}
		EndOverlaySurface();
	}

	/** @brief The files only the render graph skips: the effect manager reports its own errors for the others. */
	std::vector<std::pair<std::string, std::string>> GetGraphOnlySkips()
	{
		auto skips = ORGFxRuntime::Get().GraphSkips();
		if (!skips.empty()) {
			const auto errors = EffectManager::GetSingleton().GetAllErrors();
			std::erase_if(skips, [&](const auto& skip) {
				return std::ranges::any_of(errors, [&](const std::string& error) { return error.starts_with(skip.first + ":"); });
			});
		}
		return skips;
	}

	/** @brief Effects 11 effects that failed to compile, on FX11 or on the render graph, or 0 while the effect manager is not up. */
	uint32_t GetFailedEffectCount()
	{
		auto& effectManager = EffectManager::GetSingleton();
		if (!effectManager.IsInitialized())
			return 0;
		return effectManager.GetFailedEffectCount() + static_cast<uint32_t>(GetGraphOnlySkips().size());
	}

	void DrawShaderCompilationFailures(uint64_t failed, const Menu::ThemeSettings& themeSettings)
	{
		if (failed) {
			ImGui::TextColored(themeSettings.StatusPalette.Error, "%s",
				I18n::GetSingleton()->Format("overlay.shaders_failed", { { "count", std::to_string(failed) } },
										"ERROR: {count} shaders failed to compile. Check installation and CommunityShaders.log")
					.c_str());

			if (FeatureIssues::HasPotentialShaderModifyingFeatures()) {
				ImGui::TextColored(themeSettings.StatusPalette.Error, "%s", T("overlay.modified_features", "Features that may have modified shaders detected. Check Feature Issues in the Menu."));
			}
		}
	}

	void DrawEffects11Errors(const Menu::ThemeSettings& themeSettings)
	{
		const uint32_t effectFailed = GetFailedEffectCount();
		if (effectFailed) {
			ImGui::TextColored(themeSettings.StatusPalette.Error, "%s",
				I18n::GetSingleton()->Format("overlay.effects_failed", { { "count", std::to_string(effectFailed) } },
										"ERROR: {count} effect(s) failed to compile")
					.c_str());
			for (const auto& err : EffectManager::GetSingleton().GetAllErrors())
				ImGui::TextColored(themeSettings.StatusPalette.Error, "  %s", err.c_str());
			for (const auto& [file, reason] : GetGraphOnlySkips())
				ImGui::TextColored(themeSettings.StatusPalette.Error, "  %s: %s", file.c_str(), reason.c_str());
		}
	}

	bool IsVisibleRootWindow(ImGuiWindow* win)
	{
		if (!win || !win->WasActive || win->Hidden)
			return false;
		return !(win->ParentWindow && !win->DockIsActive) && !(win->Flags & SKIP_WINDOW_FLAGS);
	}

	// Patches DrawList background vertices for windows involved in overlap.
	void PatchOverlappingWindowBackgrounds()
	{
		auto* ctx = ImGui::GetCurrentContext();
		if (!ctx)
			return;

		using C = ThemeManager::Constants;
		const float dt = ImGui::GetIO().DeltaTime;

		struct WinInfo
		{
			ImGuiWindow* win;
			ImRect rect;
		};
		std::vector<WinInfo> windows;
		for (int i = 0; i < ctx->Windows.Size; i++) {
			auto* win = ctx->Windows[i];
			if (IsVisibleRootWindow(win))
				windows.push_back({ win, win->Rect() });
		}

		std::unordered_set<ImGuiID> overlapping;
		for (size_t i = 0; i < windows.size(); i++)
			for (size_t j = i + 1; j < windows.size(); j++)
				if (windows[i].rect.Overlaps(windows[j].rect)) {
					auto* a = windows[i].win;
					auto* b = windows[j].win;
					// Main CS window never dims; other windows yield to it
					if (IsMainWindow(a))
						overlapping.insert(b->ID);
					else if (IsMainWindow(b))
						overlapping.insert(a->ID);
					else
						overlapping.insert(a->FocusOrder > b->FocusOrder ? a->ID : b->ID);
				}

		const ImU32 bgRGB = ImGui::GetColorU32(ImGuiCol_WindowBg) & ~IM_COL32_A_MASK;

		for (auto& [win, rect] : windows) {
			const float target = overlapping.count(win->ID) ? C::OVERLAP_MIN_ALPHA : 0.0f;
			float& alpha = s_windowOverlapAlpha[win->ID];
			const float speed = (target > alpha) ? C::OVERLAP_FADEIN_SPEED : C::OVERLAP_FADEOUT_SPEED;
			alpha += (target - alpha) * (std::min)(1.0f, dt * speed);

			if (alpha < C::OVERLAP_ALPHA_EPSILON) {
				alpha = 0.0f;
				continue;
			}

			auto* dl = win->DrawList;
			if (!dl || dl->VtxBuffer.Size == 0)
				continue;

			// Clamp background rect vertex alpha (contiguous bgRGB block at start of DrawList)
			const ImU32 minA = static_cast<ImU32>(alpha * 255.0f);
			for (int v = 0; v < dl->VtxBuffer.Size; v++) {
				auto& vtx = dl->VtxBuffer[v];
				if ((vtx.col & ~IM_COL32_A_MASK) != bgRGB)
					break;
				ImU32 a = (vtx.col >> IM_COL32_A_SHIFT) & 0xFF;
				if (a > 0 && a < minA)
					vtx.col = bgRGB | (minA << IM_COL32_A_SHIFT);
			}
		}

		// Prune stale entries
		for (auto it = s_windowOverlapAlpha.begin(); it != s_windowOverlapAlpha.end();)
			it->second < C::OVERLAP_ALPHA_EPSILON ? it = s_windowOverlapAlpha.erase(it) : ++it;
	}
}  // namespace

void OverlayRenderer::RenderOverlay(
	Menu& menu,
	const std::function<void()>& processInputEventQueue,
	const std::function<void()>& drawSettings,
	const std::function<const char*(std::vector<InputCombo>)>& keyIdToString,
	float& cachedFontSize,
	float currentFontSize)
{
	// What the game thread reads of the UI is published when the frame ends, including frames that skip drawing.
	struct PublishAtEnd
	{
		Menu& menu;
		~PublishAtEnd() { menu.PublishInputState(); }
	} const publishAtEnd{ menu };
	// Engine and game writes from here go through the game-thread queue; the scope catches the ones that do not.
	const GameThread::UiFrameScope uiFrame;

	// Input reaches ImGui only through the queue: the input poll and the window proc add to it, the frame's start takes it.
	processInputEventQueue();

	// ImGui only takes game input while a CS window owns it. Otherwise status overlays
	// (compile progress, performance overlay) would react to gameplay clicks and keys, and
	// keys held while flying the editor camera would leak into the editor's widgets.
	auto& io = ImGui::GetIO();
	const bool acceptsInput = !menu.IsPreviewFlying() && menu.ShouldSwallowInput();
	io.SetAppAcceptingEvents(acceptsInput);
	if (!acceptsInput) {
		io.ClearEventsQueue();
		io.ClearInputKeys();
		io.ClearInputMouse();
		io.WantSetMousePos = false;
		ImGui::ClearActiveID();
	}

	// Before the skip check so the editor's close edge is never missed.
	auto* editorWindow = EditorWindow::GetSingleton();
	if (editorWindow->open && !EditorWindow::CanBeOpen())
		editorWindow->open = false;
	editorWindow->UpdateOpenState();
	menu.UpdateOpenFade(io.DeltaTime);
	TrackFeatureShaderBatch();

	if (ShouldSkipRendering()) {
		io.ClearInputKeys();
		io.ClearEventsQueue();
		s_windowOverlapAlpha.clear();
		HardwareCursor::Hide();
		EditorWindow::GetSingleton()->UpdateOpenState();
		return;
	}

	HandleFontReload(menu, cachedFontSize, currentFontSize);
	InitializeImGuiFrame(menu);

	RenderShaderCompilationStatus(keyIdToString);
	RenderShaderBlockingStatus();
	DrawRenderDocChip();

	// The Effects 11 editor and the Community Shaders menu are exclusive; the CS Editor hosts it.
	auto& effects11Editor = Effects11Editor::GetSingleton();
	if (effects11Editor.IsOpen() && menu.IsOpen())
		effects11Editor.Close(false);

	if (editorWindow->open) {
		bool flying = editorWindow->IsPreviewFlying();
		io.MouseDrawCursor = !flying;
		if (flying)
			io.MousePos = { -FLT_MAX, -FLT_MAX };  // prevent hover/tooltips during active flying
		editorWindow->Draw();
	} else if (effects11Editor.IsOpen()) {
		ImGui::GetIO().MouseDrawCursor = true;
		effects11Editor.Draw();
	} else if (menu.IsOpen() || menu.openFade > 0.0f || HomePageRenderer::ShouldShowFirstTimeSetup()) {
		ImGui::GetIO().MouseDrawCursor = menu.IsOpen() || HomePageRenderer::ShouldShowFirstTimeSetup();
		if (menu.IsOpen() || menu.openFade > 0.0f) {
			const auto& context = *ImGui::GetCurrentContext();
			const bool editedBefore = context.ActiveIdHasBeenEditedThisFrame;
			drawSettings();
			// Only frames that edited something pay for the check; search boxes edit too, so it compares.
			const bool edited = !editedBefore && context.ActiveIdHasBeenEditedThisFrame;
			if (edited)
				globals::state->CheckCoreSettingsChanged();
			SettingsTabRenderer::CheckThemeChanged(edited || ImGui::IsMouseReleased(ImGuiMouseButton_Left) || context.NavActivateId != 0);
		}
	} else {
		ImGui::GetIO().MouseDrawCursor = false;
	}

	// Enabling a Baseline pack can happen from either the menu or the CS editor, and the answer outlives the page.
	if (editorWindow->open || menu.IsOpen())
		UnifiedPresetCatalog::GetSingleton().DrawBaselineOverlapPrompt();

	// The editor draws the notifications in its own frame; while it is closed they still need a host,
	// e.g. the "cannot open in a loading screen" warning raised by the toggle hotkey.
	if (!editorWindow->open)
		Util::Notifications::Draw();

	RenderFeatureOverlays();
	RenderFirstTimeSetupOverlay();
	HandleABTesting();
	PatchOverlappingWindowBackgrounds();
	FinalizeImGuiFrame();
}

bool OverlayRenderer::ShouldSkipRendering()
{
	auto shaderCache = globals::shaderCache;
	auto failed = shaderCache->GetCurrentFailedCount();
	auto hide = shaderCache->IsHideErrors();
	auto* abTestingManager = ABTestingManager::GetSingleton();
	auto* renderDoc = RenderDoc::GetSingleton();

	const uint32_t effectFailed = GetFailedEffectCount();

	return !(shaderCache->IsCompiling() ||
			 globals::features::drawcallLimitFix.GetPipelinePrecompileProgress().pending ||
			 ShowPlayPipelines(globals::features::drawcallLimitFix.GetPlayPipelineProgress()) ||
			 s_featureShadersPending ||
			 Menu::GetSingleton()->IsOpen() ||
			 Menu::GetSingleton()->openFade > 0.0f ||
			 HomePageRenderer::ShouldShowFirstTimeSetup() ||
			 EditorWindow::GetSingleton()->open ||
			 Util::Notifications::HasAny() ||
			 Effects11Editor::GetSingleton().IsOpen() ||
			 abTestingManager->IsEnabled() ||
			 (failed && !hide) ||
			 effectFailed ||
			 globals::features::performanceOverlay.IsOverlayVisible() ||
			 globals::features::performanceOverlay.settings.ShowWeatherPicker ||
			 renderDoc->ShouldShowOverlay() ||
			 RenderGraph::Engine::Tripwire::ForeignDraws::HasNativeOverlay());
}

void OverlayRenderer::HandleFontReload(Menu& menu, float& cachedFontSize, float currentFontSize)
{
	bool fontSizeChanged = std::abs(cachedFontSize - currentFontSize) > ThemeManager::Constants::FONT_CACHE_EPSILON;
	std::string desiredSignature = menu.BuildFontSignature(currentFontSize);
	bool signatureChanged = desiredSignature != MenuFonts::GetAtlasState().cachedFontSignature;

	if (fontSizeChanged || signatureChanged) {
		if (!ThemeManager::ReloadFont(menu, cachedFontSize)) {
			logger::warn("OverlayRenderer::HandleFontReload() - Font reload failed");
		}
	}
}

void OverlayRenderer::InitializeImGuiFrame(Menu& menu)
{
	// Start the Dear ImGui frame
	{
		ZoneScopedN("CS.Present.Overlay.ImplNewFrame");
		ImGuiRenderer::NewFrame();
		ImGui_ImplWin32_NewFrame();
	}

	DXGI_SWAP_CHAIN_DESC desc{};
	{
		ZoneScopedN("CS.Present.Overlay.SwapChainDesc");
		globals::d3d::swapChain->GetDesc(&desc);
	}

	const float displayW = static_cast<float>(desc.BufferDesc.Width);
	const float displayH = static_cast<float>(desc.BufferDesc.Height);
	Util::UpdateImGuiInput(desc.OutputWindow, displayW, displayH);

	ImGui::NewFrame();
	// Native mode: other plugins' overlays, under CS's windows.
	RenderGraph::Engine::Tripwire::ForeignDraws::DrawNativeOverlay();

	// Detect display size change (cross-session via ini handler, mid-session via member)
	const float2 currentDisplaySize{ displayW, displayH };
	if (menu.lastDisplaySize.x > 0.f && menu.lastDisplaySize != currentDisplaySize) {
		logger::info("Display size changed: {}x{} -> {}x{}, resetting window layout",
			menu.lastDisplaySize.x, menu.lastDisplaySize.y, currentDisplaySize.x, currentDisplaySize.y);
		menu.resetLayout = true;
		EditorWindow::GetSingleton()->resetLayout = true;
		Effects11Editor::GetSingleton().RequestLayoutReset();
	}
	menu.lastDisplaySize = currentDisplaySize;

	ThemeManager::SetupImGuiStyle(menu);
}

void OverlayRenderer::RenderShaderCompilationStatus(const std::function<const char*(std::vector<InputCombo>)>& keyIdToString)
{
	auto shaderCache = globals::shaderCache;
	auto failed = shaderCache->GetCurrentFailedCount();
	auto hide = shaderCache->IsHideErrors();

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;

	uint64_t totalShaders = shaderCache->GetTotalTasks();
	uint64_t compiledShaders = shaderCache->GetCompletedTasks();

	auto state = globals::state;
	auto& themeSettings = Menu::GetSingleton()->GetTheme();

	const uint32_t effectFailed = GetFailedEffectCount();
	const bool showFailures = (failed && !hide) || effectFailed;
	// The pool can hold tasks the compilation set does not count (ORG requests). With nothing counted the card would show
	// "0/0" for a frame or two after a load, so it shows only counted work.
	const bool compiling = shaderCache->IsCompiling() && totalShaders > 0;
	// DCLF's startup pipeline step, after the shader compile.
	const auto pipelines = globals::features::drawcallLimitFix.GetPipelinePrecompileProgress();
	// DCLF's builds in play, once they outlast a moment. The startup step's card covers the menu's.
	const auto playPipelines = globals::features::drawcallLimitFix.GetPlayPipelineProgress();
	const bool showPlayPipelines = !pipelines.pending && ShowPlayPipelines(playPipelines);
	if (!compiling && !pipelines.pending && !showPlayPipelines && !s_featureShadersPending && !showFailures)
		return;

	// Card accent: errors win, else plain progress
	const ImVec4 accent = showFailures ? themeSettings.StatusPalette.Error : themeSettings.StatusPalette.InfoColor;

	if (!BeginOverlayCard(ImVec2(pos, pos))) {
		EndOverlayCard(accent);
		return;
	}

	if (compiling) {
		const std::unordered_map<std::string, std::string> statsArg{ { "stats", shaderCache->GetShaderStatsString(!state->IsDeveloperMode()) } };
		const auto progressTitle = shaderCache->backgroundCompilation ?
		                               I18n::GetSingleton()->Format("overlay.compiling_shaders_background", statsArg, "Background Compiling Shaders: {stats}") :
		                               I18n::GetSingleton()->Format("overlay.compiling_shaders", statsArg, "Compiling Shaders: {stats}");
		ImGui::TextUnformatted(progressTitle.c_str());
		DrawCompileProgressBar(compiledShaders, totalShaders);
		if (state->IsDeveloperMode()) {
			const auto threadLimit = static_cast<int>(SIE::ShaderCache::GetCompilationJobLimit());
			const auto compilationRunning = static_cast<int>(shaderCache->GetCompilationJobs());
			int heavyInFlight = shaderCache->GetHeavyTasksInFlight();
			int heavyLimit = static_cast<int>(Util::GetPerformanceCoreCount());
			uint64_t slow = shaderCache->GetSlowTasks();
			uint64_t verySlow = shaderCache->GetVerySlowTasks();
			ImGui::Text(T("overlay.compile_threads", "Threads: %d / %d limit | Heavy: %d / %d P-cores | %d workers"),
				compilationRunning,
				threadLimit,
				heavyInFlight,
				heavyLimit,
				static_cast<int>(RenderGraph::Frame::SharedExecutor().Workers()));
			if (slow > 0) {
				ImGui::Text(T("overlay.slow_shaders", "Slow shaders: %llu (very slow: %llu)"), slow, verySlow);
			}
		}
		if (!shaderCache->backgroundCompilation && shaderCache->menuLoaded) {
			const auto skipShadersText = I18n::GetSingleton()->Format("overlay.skip_compilation",
				{ { "key", keyIdToString(Menu::GetSingleton()->GetSettings().SkipCompilationKey) } },
				"Press {key} to proceed without completing shader compilation.");
			ImGui::TextUnformatted(skipShadersText.c_str());
			ImGui::TextUnformatted(T("overlay.uncompiled_warning", "WARNING: Uncompiled shaders will have visual errors or cause stuttering when loading."));
		}
	}

	const auto drawPreparing = [&] {
		const auto stagesTitle = I18n::GetSingleton()->Format("overlay.dclf_pipeline_shaders",
			{ { "done", std::to_string(pipelines.stagesFinished) }, { "total", std::to_string(pipelines.stages) } }, "Preparing shaders for DCLF pipelines: {done} / {total}");
		ImGui::TextUnformatted(stagesTitle.c_str());
		DrawCompileProgressBar(pipelines.stagesFinished, pipelines.stages);
	};

	if (pipelines.pending) {
		// No pipeline builds before its shaders are ready, so until the first one is done their progress is the one that moves.
		if (pipelines.preparing) {
			drawPreparing();
		} else {
			const auto pipelinesTitle = I18n::GetSingleton()->Format("overlay.dclf_pipelines",
				{ { "done", std::to_string(pipelines.finished) }, { "total", std::to_string(pipelines.total) } }, "Building DCLF pipelines: {done} / {total}");
			const float pipelinesPercent = pipelines.total ? static_cast<float>(pipelines.finished) / static_cast<float>(pipelines.total) : 0.0f;
			const auto pipelinesOverlay = fmt::format("{}/{} ({:2.1f}%)", pipelines.finished, pipelines.total, 100 * pipelinesPercent);
			ImGui::TextUnformatted(pipelinesTitle.c_str());
			ImGui::ProgressBar(pipelinesPercent, ImVec2(0.0f, 0.0f), pipelinesOverlay.c_str());
		}
		// The shader compile's card above already names the skip key while it runs.
		if (!compiling && !shaderCache->backgroundCompilation && shaderCache->menuLoaded) {
			// The main menu does not wait for them; a load holds its world until they are built (DCLF's load hold).
			const auto skipPipelinesText = I18n::GetSingleton()->Format("overlay.dclf_pipelines_skip_load",
				{ { "key", keyIdToString(Menu::GetSingleton()->GetSettings().SkipCompilationKey) } },
				"Loading a game waits for them. Press {key} to load without waiting: objects they draw appear when their pipeline is ready.");
			ImGui::TextUnformatted(skipPipelinesText.c_str());
		}
	}

	if (showPlayPipelines && pipelines.preparing) {
		drawPreparing();
	} else if (showPlayPipelines) {
		const auto playTitle = I18n::GetSingleton()->Format("overlay.dclf_play_pipelines",
			{ { "done", std::to_string(playPipelines.finished) }, { "total", std::to_string(playPipelines.total) } },
			"Compiling DCLF pipelines: {done} / {total}");
		ImGui::TextUnformatted(playTitle.c_str());
		DrawCompileProgressBar(playPipelines.finished, playPipelines.total);
		ImGui::TextUnformatted(T("overlay.dclf_play_pipelines_note", "Objects that use them appear once their pipeline is built."));
	}

	if (s_featureShadersPending) {
		ImGui::TextUnformatted(T("overlay.compiling_feature_shaders", "Compiling Feature Shaders"));
		DrawCompileProgressBar(s_featureShaderBatchSize - s_featureShadersPending, s_featureShaderBatchSize);
		ImGui::TextUnformatted(T("overlay.feature_shaders_pending", "Some effects (e.g. Physical Sky) stay inactive until this finishes."));
	}

	if (showFailures) {
		DrawShaderCompilationFailures(hide ? 0 : failed, themeSettings);
		DrawEffects11Errors(themeSettings);
	}

	EndOverlayCard(accent);
}

void OverlayRenderer::RenderFeatureOverlays()
{
	// load overlays
	for (Feature* feat : Feature::GetFeatureList()) {
		if (feat && feat->loaded) {
			if (auto* overlay = dynamic_cast<OverlayFeature*>(feat)) {
				overlay->DrawOverlay();
			}
		}
	}
}

void OverlayRenderer::HandleABTesting()
{
	// A/B Testing management
	auto* abTestingManager = ABTestingManager::GetSingleton();
	abTestingManager->Update();

	// Always update test data during TEST phase, regardless of overlay visibility
	if (abTestingManager->IsEnabled()) {
		globals::features::performanceOverlay.UpdateAllShaderTestData();

		// Add A/B test aggregator data collection here
		auto& overlay = globals::features::performanceOverlay;
		// A test compares the CS passes' GPU time too, so it times passes while it runs.
		auto [mainRows, summaryRows] = overlay.BuildDrawCallRows(true);
		std::vector<DrawCallRow> allRows = mainRows;
		allRows.insert(allRows.end(), summaryRows.begin(), summaryRows.end());

		// Update the A/B test aggregator with current frame data
		abTestingManager->GetAggregator().OnFrame(allRows);
	}

	// Draw A/B testing overlay
	abTestingManager->DrawOverlayUI();
}

void OverlayRenderer::FinalizeImGuiFrame()
{
	// MouseDrawCursor says whether this frame shows a cursor. It stays set only when the cursor is drawn into the frame.
	if (auto& io = ImGui::GetIO(); io.MouseDrawCursor && Menu::GetSingleton()->GetSettings().UseHardwareCursor) {
		const auto* window = ImGui::GetMainViewport();
		const float themeScale = Menu::GetSingleton()->GetTheme().Cursor.Scale;
		const float scale = (themeScale > 0.0f ? themeScale : 1.0f) * ImGui::GetStyle().MouseCursorScale / Util::GetScreenScaleRatio().y;
		if (HardwareCursor::Publish(static_cast<HWND>(window->PlatformHandleRaw), ImGui::GetMouseCursor(), scale))
			io.MouseDrawCursor = false;
	} else
		HardwareCursor::Hide();

	if (auto* menu = Menu::GetSingleton();
		menu && menu->GetSettings().Theme.UseCustomCursor && Util::CursorLoader::GetLoadedCount() > 0) {
		Util::CursorLoader::DrawCustomCursor(*menu);
	}

	ImGui::Render();

	// Apply background blur behind ImGui windows before rendering them

	{
		ZoneScopedN("CS.Present.Overlay.RenderDrawData");
		// The backend grows its vertex and index buffers, and uploads font atlas pages, here.
		Vram::OwnerScope vramScope("CS/Menu");
		ImGuiRenderer::RenderDrawData(ImGui::GetDrawData());
	}
}

void OverlayRenderer::RenderFirstTimeSetupOverlay()
{
	if (HomePageRenderer::ShouldShowFirstTimeSetup()) {
		HomePageRenderer::RenderFirstTimeSetupDialog();
	}
}

void OverlayRenderer::RenderShaderBlockingStatus()
{
	auto shaderCache = globals::shaderCache;
	auto state = globals::state;

	if (!state->IsDeveloperMode() || shaderCache->blockedKey.empty()) {
		return;
	}

	const float scale = Util::GetUIScale();
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * scale;

	// Stack below shader compilation window if visible
	float yPos = pos;
	if (auto* shaderWin = ImGui::FindWindowByName("ShaderCompilationInfo")) {
		if (shaderWin->Active) {
			yPos = shaderWin->Pos.y + shaderWin->Size.y + ImGui::GetStyle().ItemSpacing.y;
		}
	}
	// Also stack below water cache overlay if visible
	if (auto* waterWin = ImGui::FindWindowByName("UWCacheCreationInfo")) {
		if (waterWin->Active && waterWin->Pos.y + waterWin->Size.y > yPos) {
			yPos = waterWin->Pos.y + waterWin->Size.y + ImGui::GetStyle().ItemSpacing.y;
		}
	}
	ImGui::SetNextWindowPos(ImVec2(pos, yPos));
	if (!ImGui::Begin("ShaderBlockingInfo", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
		ImGui::End();
		return;
	}

	Util::Text::Error(T("overlay.shader_blocking_active", "Shader Blocking Active"));
	ImGui::Text(T("overlay.blocked_shader", "Blocked: %s"), shaderCache->blockedKey.c_str());

	// Try to get more details from active shaders
	auto activeShaders = shaderCache->GetActiveShaders();

	// Find the index of the blocked shader in the active list (or show N/A if not found)
	size_t blockedIndex = 0;
	bool foundBlocked = false;
	for (size_t i = 0; i < activeShaders.size(); ++i) {
		if (activeShaders[i].key == shaderCache->blockedKey) {
			blockedIndex = i + 1;  // 1-based indexing for display
			foundBlocked = true;
			break;
		}
	}

	if (foundBlocked) {
		ImGui::Text(T("overlay.blocked_index", "Index: %zu/%zu"), blockedIndex, activeShaders.size());
	} else {
		ImGui::Text(T("overlay.blocked_index_unknown", "Index: N/A (%zu active)"), activeShaders.size());
	}

	for (const auto& shader : activeShaders) {
		if (shader.key == shaderCache->blockedKey) {
			ImGui::Text(T("overlay.blocked_details", "Type: %s | Class: %s | Descriptor: 0x%X"),
				magic_enum::enum_name(shader.shaderType).data(),
				magic_enum::enum_name(shader.shaderClass).data(),
				shader.descriptor);
			break;
		}
	}

	ImGui::End();
}
