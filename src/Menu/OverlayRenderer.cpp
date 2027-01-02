#include "OverlayRenderer.h"
#include "HomePageRenderer.h"
#include "ThemeManager.h"

#include <chrono>
#include <dxgi.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "CSEditor/EditorWindow.h"
#include "Compat/ReShade.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "Feature.h"
#include "Features/Effects11/Editor/Effects11Editor.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/Passes/FxRuntime.h"
#include "Features/RenderDoc.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/CursorLoader.h"
#include "Menu/FontAtlasState.h"
#include "Menu/HardwareCursor.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/ImGuiRenderer.h"
#include "Menu/SettingsTabRenderer.h"
#include "Menu/TextureViewer.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "RenderGraph/ProgramService.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/FormReload.h"
#include "Utils/GameThread.h"
#include "Utils/Notifications.h"
#include "Utils/UISurface.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"

#include <ORGModuleServices/Async/BuildPump.h>

namespace
{
	std::unordered_map<ImGuiID, float> s_windowOverlapAlpha;

	/**
	* @brief The graph's program builds, sampled once per frame by TrackFeatureShaderBatch. DCLF's pipeline precompile has its own bar.
	*/
	uint32_t s_featureShadersPending = 0;
	/** @brief Largest pending count since the queue last drained; the graph only tracks what is left. */
	uint32_t s_featureShaderBatchSize = 0;
	std::chrono::steady_clock::time_point s_featureShaderBatchStart{};
	/** @brief A batch gets a card once it outlasts this, so a build or two in play does not flash it. */
	constexpr double kShowBuildsAfterSeconds = 0.5;

	/** @brief Samples the graph's program builds; must run every frame so a drained queue resets the batch. */
	void TrackFeatureShaderBatch()
	{
		const bool running = s_featureShadersPending != 0;
		s_featureShadersPending = RenderGraph::Programs::PendingBuilds();
		if (!running)
			s_featureShaderBatchStart = std::chrono::steady_clock::now();
		s_featureShaderBatchSize = s_featureShadersPending ? (std::max)(s_featureShaderBatchSize, s_featureShadersPending) : 0;
	}

	bool ShowFeatureShaders()
	{
		return s_featureShadersPending &&
		       std::chrono::duration<double>(std::chrono::steady_clock::now() - s_featureShaderBatchStart).count() >= kShowBuildsAfterSeconds;
	}

	/** @brief Full-width progress bar labelled "done/total (percent)". */
	void DrawCompileProgressBar(uint64_t completed, uint64_t total)
	{
		const float percent = total ? (float)completed / (float)total : 0.0f;
		const auto progressOverlay = fmt::format("{}/{} ({:2.1f}%)", completed, total, 100 * percent);
		ImGui::ProgressBar(percent, ImVec2(0.0f, 0.0f), progressOverlay.c_str());
	}

	/**
	 * @brief Whether DCLF's play builds get a card.
	 * Frames a load hold keeps off screen are not presented, so the card shows at loading screens and in play.
	 */
	bool ShowPlayPipelines(const org::async::ForegroundBuildProgress& a_progress)
	{
		return a_progress.active && a_progress.total > 0 && a_progress.seconds >= kShowBuildsAfterSeconds;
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
	 * @brief Draws an auto-sized status window on the themed OverlayCard surface, kept behind the main menu.
	 *
	 * ImGui sizes the window by the last frame it was drawn in. The surface takes the size of the content itself, so a card that
	 * opens with other text, or whose text changes, has the right size at once.
	 *
	 * @param name ImGui window name.
	 * @param position Screen position of the pivot point.
	 * @param pivot Window anchor: (0, 0) is its top-left corner, (1, 0) its top-right.
	 * @param padding Window padding in pixels, already scaled.
	 * @param accent Colour of a thin border and a left stripe, or none.
	 * @param content Submits the widgets.
	 */
	void DrawOverlaySurface(const char* name, const ImVec2& position, const ImVec2& pivot, const ImVec2& padding, ImGuiWindowFlags extraFlags,
		const std::optional<ImVec4>& accent, auto&& content)
	{
		using Constants = ThemeManager::Constants;
		ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
		ImGui::SetNextWindowBgAlpha(0.0f);  // The surface is drawn below
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetStyle().FrameRounding * Constants::TOAST_ROUNDING_SCALE);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		const bool visible = ImGui::Begin(name, nullptr,
			ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | extraFlags);
		ImGuiWindow* window = ImGui::GetCurrentWindow();
		KeepBehindMainWindow(window);
		if (visible) {
			Util::Surface::Options surface;
			surface.rounding = ImGui::GetStyle().WindowRounding;
			const ImGuiViewport* viewport = ImGui::GetMainViewport();
			const ImVec2 p0 = window->Pos;
			ImVec2 p1;
			{
				Util::UnderlayScope underlay;
				// The window's own clip rect has the last size too.
				ImGui::PushClipRect(viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y), false);
				content();
				ImGui::PopClipRect();
				p1 = ImVec2(window->DC.CursorMaxPos.x + padding.x, window->DC.CursorMaxPos.y + padding.y);
				Util::Surface::Draw(underlay.Background(), p0, p1, Util::Surface::Role::OverlayCard, surface);
			}
			if (accent) {
				const float scale = Util::GetUIScale();
				const ImU32 color = ImGui::ColorConvertFloat4ToU32(ImVec4(accent->x, accent->y, accent->z, Constants::TOAST_ACCENT_ALPHA));
				Util::Surface::DrawAccentFrame(window->DrawList, p0, p1, color, surface.rounding, Constants::TOAST_BORDER_THICKNESS * scale, Constants::TOAST_STRIPE_WIDTH * scale);
			}
		}
		ImGui::End();
		ImGui::PopStyleVar(3);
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

		DrawOverlaySurface("RenderDocInfo", topRight, ImVec2(1.0f, 0.0f), padding, ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing, std::nullopt, [&] {
			const float gap = Constants::ICON_LABEL_GAP * scale;
			ImGui::PushStyleColor(ImGuiCol_Text, Menu::GetSingleton()->GetTheme().StatusPalette.Warning);
			Icons::Text(Icons::TI(ICON_TI_APERTURE));
			ImGui::PopStyleColor();
			ImGui::SameLine(0.0f, gap);
			ImGui::TextUnformatted(T("feature.developer_tools.renderdoc", "RenderDoc"));
			ImGui::SameLine(0.0f, gap);
			ImGui::TextDisabled("%s", T("overlay.renderdoc_capture_hint", "F12 to capture"));
		});
	}

	/** @brief The Effects 11 errors, a line each, and the number of files they are about. */
	struct EffectErrors
	{
		std::uint32_t files = 0;
		std::vector<std::string> lines;

		bool operator==(const EffectErrors&) const = default;
	};

	/** @brief The effects that failed to load, and those the render graph cannot run. */
	EffectErrors FindEffectErrors()
	{
		auto& effectManager = EffectManager::GetSingleton();
		if (!effectManager.IsInitialized())
			return {};
		EffectErrors errors{ effectManager.GetFailedEffectCount(), effectManager.GetAllErrors() };
		// Files that loaded, so none of them is among the effect manager's.
		for (const auto& [file, reason] : FxRuntime::Get().GraphSkips()) {
			++errors.files;
			errors.lines.push_back(fmt::format("{}: {}", file, reason));
		}
		return errors;
	}

	/**
	 * @brief The Effects 11 errors the card shows now. They leave the screen after a few seconds, since a player mostly cannot repair a
	 * preset's file, and come back when they change.
	 */
	const EffectErrors& ShownEffectErrors()
	{
		static constexpr auto kShownFor = std::chrono::seconds(5);
		static const EffectErrors kNone{};
		static EffectErrors errors;
		static std::chrono::steady_clock::time_point since;
		const auto now = std::chrono::steady_clock::now();
		if (auto found = FindEffectErrors(); found != errors) {
			errors = std::move(found);
			since = now;
		}
		return globals::shaderCache->IsHideErrors() || now - since >= kShownFor ? kNone : errors;
	}

	void DrawEffects11Errors(const EffectErrors& errors, const Menu::ThemeSettings& themeSettings)
	{
		ImGui::TextColored(themeSettings.StatusPalette.Error, "%s",
			I18n::GetSingleton()->Format("overlay.effects_failed", { { "count", std::to_string(errors.files) } },
									"ERROR: {count} effect(s) failed to compile")
				.c_str());
		for (const auto& line : errors.lines)
			ImGui::TextColored(themeSettings.StatusPalette.Error, "  %s", line.c_str());
	}

	/** @brief The note about a ReShade that stays idle is up for this long after the overlay's first frame. The home page keeps it. */
	bool ShowIdleReShade()
	{
		static constexpr auto kShownFor = std::chrono::seconds(15);
		static const auto since = std::chrono::steady_clock::now();
		return !Compat::ReShade::IdleFile().empty() && std::chrono::steady_clock::now() - since < kShownFor;
	}

	void DrawIdleReShade(const Menu::ThemeSettings& themeSettings)
	{
		ImGui::TextColored(themeSettings.StatusPalette.Warning, "%s",
			I18n::GetSingleton()->Format("overlay.reshade_idle", { { "file", Compat::ReShade::IdleFile() } },
									"WARNING: ReShade does nothing: it is installed for DirectX ({file}), and the game is drawn with Vulkan")
				.c_str());
		ImGui::TextUnformatted(T("overlay.reshade_idle_advice", "  Remove that file and install ReShade for Vulkan, or choose DirectX 12 under Graphics API in this mod's menu."));
	}

	/** @brief What the status card tells, collected once a frame. */
	struct OverlayStatus
	{
		const SIE::ShaderCache& shaders = *globals::shaderCache;
		SceneRenderer::Api::PrecompileProgress pipelines = globals::features::drawcallLimitFix.GetPipelinePrecompileProgress();
		org::async::ForegroundBuildProgress playPipelines = globals::features::drawcallLimitFix.GetPlayPipelineProgress();
		const EffectErrors& effectErrors = ShownEffectErrors();
		bool compiling = globals::shaderCache->IsCompiling();
		// The startup step's text covers the menu's builds.
		bool showPlayPipelines = !pipelines.pending && ShowPlayPipelines(playPipelines);
		bool showFeatureShaders = ShowFeatureShaders();
		bool idleReShade = ShowIdleReShade();

		bool Any() const { return compiling || pipelines.pending || showPlayPipelines || showFeatureShaders || effectErrors.files || idleReShade; }
	};

	void DrawStatusText(const OverlayStatus& a_status, const Menu::ThemeSettings& themeSettings)
	{
		const auto& shaders = a_status.shaders;
		const std::string skipKey = Util::Input::KeyIdToString(Menu::GetSingleton()->GetSettings().SkipCompilationKey);
		if (a_status.compiling) {
			const std::unordered_map<std::string, std::string> statsArg{ { "stats", shaders.GetCompileTime() } };
			const auto progressTitle = shaders.backgroundCompilation ?
			                               I18n::GetSingleton()->Format("overlay.compiling_shaders_background", statsArg, "Background Compiling Shaders: {stats}") :
			                               I18n::GetSingleton()->Format("overlay.compiling_shaders", statsArg, "Compiling Shaders: {stats}");
			ImGui::TextUnformatted(progressTitle.c_str());
			DrawCompileProgressBar(shaders.GetCompletedTasks(), shaders.GetTotalTasks());
			if (!shaders.backgroundCompilation && shaders.menuLoaded) {
				const auto skipShadersText = I18n::GetSingleton()->Format("overlay.skip_compilation",
					{ { "key", skipKey } },
					"Press {key} to proceed without completing shader compilation.");
				ImGui::TextUnformatted(skipShadersText.c_str());
				ImGui::TextUnformatted(T("overlay.uncompiled_warning", "WARNING: Uncompiled shaders will have visual errors or cause stuttering when loading."));
			}
		}

		if ((a_status.pipelines.pending || a_status.showPlayPipelines) && a_status.pipelines.preparing) {
			// No pipeline builds before its shaders are ready, so until the first one is done their progress is the one that moves.
			const auto stagesTitle = I18n::GetSingleton()->Format("overlay.dclf_pipeline_shaders",
				{ { "done", std::to_string(a_status.pipelines.stagesFinished) }, { "total", std::to_string(a_status.pipelines.stages) } }, "Preparing shaders for DCLF pipelines: {done} / {total}");
			ImGui::TextUnformatted(stagesTitle.c_str());
			DrawCompileProgressBar(a_status.pipelines.stagesFinished, a_status.pipelines.stages);
		} else if (a_status.pipelines.pending) {
			const auto pipelinesTitle = I18n::GetSingleton()->Format("overlay.dclf_pipelines",
				{ { "done", std::to_string(a_status.pipelines.finished) }, { "total", std::to_string(a_status.pipelines.total) } }, "Building DCLF pipelines: {done} / {total}");
			ImGui::TextUnformatted(pipelinesTitle.c_str());
			DrawCompileProgressBar(a_status.pipelines.finished, a_status.pipelines.total);
		} else if (a_status.showPlayPipelines) {
			const auto playTitle = I18n::GetSingleton()->Format("overlay.dclf_play_pipelines",
				{ { "done", std::to_string(a_status.playPipelines.finished) }, { "total", std::to_string(a_status.playPipelines.total) } },
				"Compiling DCLF pipelines: {done} / {total}");
			ImGui::TextUnformatted(playTitle.c_str());
			DrawCompileProgressBar(a_status.playPipelines.finished, a_status.playPipelines.total);
			ImGui::TextUnformatted(T("overlay.dclf_play_pipelines_note", "Objects that use them appear once their pipeline is built."));
		}
		// The shader compile's card above already names the skip key while it runs.
		if (a_status.pipelines.pending && !a_status.compiling && !shaders.backgroundCompilation && shaders.menuLoaded) {
			// The main menu does not wait for them; a load holds its world until they are built (DCLF's load hold).
			const auto skipPipelinesText = I18n::GetSingleton()->Format("overlay.dclf_pipelines_skip_load",
				{ { "key", skipKey } },
				"Loading a game waits for them. Press {key} to load without waiting: objects they draw appear when their pipeline is ready.");
			ImGui::TextUnformatted(skipPipelinesText.c_str());
		}

		if (a_status.showFeatureShaders) {
			ImGui::TextUnformatted(T("overlay.compiling_feature_shaders", "Compiling Feature Shaders"));
			DrawCompileProgressBar(s_featureShaderBatchSize - s_featureShadersPending, s_featureShaderBatchSize);
			ImGui::TextUnformatted(T("overlay.feature_shaders_pending", "Some effects (e.g. Physical Sky) can stay inactive until this finishes."));
		}

		if (a_status.effectErrors.files)
			DrawEffects11Errors(a_status.effectErrors, themeSettings);
		if (a_status.idleReShade)
			DrawIdleReShade(themeSettings);
	}

	/** @brief The card in the top-left corner. */
	void DrawStatusCard(const OverlayStatus& a_status)
	{
		if (!a_status.Any())
			return;
		using Constants = ThemeManager::Constants;
		const float scale = Util::GetUIScale();
		const float pos = Constants::OVERLAY_WINDOW_POSITION * scale;
		const auto& themeSettings = Menu::GetSingleton()->GetTheme();
		// Errors win, then warnings, else plain progress
		const ImVec4 accent = a_status.effectErrors.files ? themeSettings.StatusPalette.Error :
		                      a_status.idleReShade        ? themeSettings.StatusPalette.Warning :
		                                                    themeSettings.StatusPalette.InfoColor;
		DrawOverlaySurface("ShaderCompilationInfo", ImVec2(pos, pos), ImVec2(0.0f, 0.0f),
			ImVec2((Constants::TOAST_PADDING_X + Constants::TOAST_STRIPE_WIDTH) * scale, Constants::TOAST_PADDING_Y * scale), 0, accent,
			[&] { DrawStatusText(a_status, themeSettings); });
	}

	/** @brief Whether anything besides the status card is on the screen. */
	bool DrawsAnythingElse(const Menu& menu)
	{
		return menu.IsOpen() ||
		       menu.openFade > 0.0f ||
		       HomePageRenderer::ShouldShowFirstTimeSetup() ||
		       EditorWindow::GetSingleton()->open ||
		       Util::Notifications::HasAny() ||
		       Effects11Editor::GetSingleton().IsOpen() ||
		       ABTestingManager::GetSingleton()->IsEnabled() ||
		       globals::features::performanceOverlay.IsOverlayVisible() ||
		       globals::features::performanceOverlay.settings.ShowWeatherPicker ||
		       RenderDoc::GetSingleton()->ShouldShowOverlay() ||
		       RenderGraph::Engine::Tripwire::ForeignDraws::HasNativeOverlay();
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

void OverlayRenderer::RenderOverlay(Menu& menu)
{
	// What the game thread reads of the UI is published when the frame ends, including frames that skip drawing.
	struct PublishAtEnd
	{
		Menu& menu;
		~PublishAtEnd() { menu.PublishInputState(); }
	} const publishAtEnd{ menu };
	// Engine and game writes from here go through the game-thread queue; the scope catches the ones that do not.
	const GameThread::UiFrameScope uiFrame;
	TextureViewer::BeginFrame();

	// Input reaches ImGui only through the queue: the input poll and the window proc add to it, the frame's start takes it.
	menu.ProcessInputEventQueue();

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

	const OverlayStatus status;
	if (!status.Any() && !DrawsAnythingElse(menu)) {
		io.ClearInputKeys();
		io.ClearEventsQueue();
		s_windowOverlapAlpha.clear();
		HardwareCursor::Hide();
		EditorWindow::GetSingleton()->UpdateOpenState();
		return;
	}

	HandleFontReload(menu);
	InitializeImGuiFrame(menu);

	DrawStatusCard(status);
	DrawRenderDocChip();

	// The Effects 11 editor and the Community Shaders menu are exclusive; the CS Editor hosts it.
	auto& effects11Editor = Effects11Editor::GetSingleton();
	if (effects11Editor.IsOpen() && menu.IsOpen())
		effects11Editor.Close(false);

	// Pages and overlays look up locations, weathers and other forms. While the game replaces those, the loading screen still draws
	// this frame, without them.
	const Util::FormReload::Reading forms;
	if (!forms) {
		io.MouseDrawCursor = false;
	} else if (editorWindow->open) {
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
			menu.DrawSettings();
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
	if (forms && (editorWindow->open || menu.IsOpen()))
		UnifiedPresetCatalog::GetSingleton().DrawBaselineOverlapPrompt();

	// The editor draws the notifications in its own frame; while it is closed they still need a host,
	// e.g. the "cannot open in a loading screen" warning raised by the toggle hotkey.
	if (!editorWindow->open)
		Util::Notifications::Draw();

	if (forms)
		RenderFeatureOverlays();
	RenderFirstTimeSetupOverlay();
	ABTestingManager::GetSingleton()->Update();
	ABTestingManager::GetSingleton()->DrawOverlayUI();
	PatchOverlappingWindowBackgrounds();
	FinalizeImGuiFrame();
}

bool OverlayRenderer::HasEffectErrors()
{
	return FindEffectErrors().files != 0;
}

void OverlayRenderer::HandleFontReload(Menu& menu)
{
	auto& atlas = MenuFonts::GetAtlasState();
	// Only the menu's font page shows the previews.
	if (!menu.IsOpen() && std::exchange(atlas.wantsFontPreviewAtlas, false))
		atlas.pendingFontReload = true;
	const float fontSize = ThemeManager::ResolveFontSize(menu);
	if (!atlas.pendingFontReload && std::abs(atlas.cachedFontSize - fontSize) <= ThemeManager::Constants::FONT_CACHE_EPSILON &&
		menu.BuildFontSignature(fontSize) == atlas.cachedFontSignature)
		return;
	// A failure retries next frame.
	atlas.pendingFontReload = !ThemeManager::ReloadFont(menu, atlas.cachedFontSize);
	if (atlas.pendingFontReload)
		logger::warn("[Menu] the fonts could not be loaded again");
}

void OverlayRenderer::InitializeImGuiFrame(Menu& menu)
{
	// Start the Dear ImGui frame
	ImGuiRenderer::NewFrame();
	ImGui_ImplWin32_NewFrame();

	DXGI_SWAP_CHAIN_DESC desc{};
	globals::d3d::swapChain->GetDesc(&desc);

	const float displayW = static_cast<float>(desc.BufferDesc.Width);
	const float displayH = static_cast<float>(desc.BufferDesc.Height);
	Util::UpdateImGuiInput(desc.OutputWindow, displayW, displayH);

	ImGui::NewFrame();
	// Other plugins' overlays, under CS's windows.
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

void OverlayRenderer::FinalizeImGuiFrame()
{
	// MouseDrawCursor says whether this frame shows a cursor. It stays set only when the cursor is drawn into the frame.
	if (auto& io = ImGui::GetIO(); io.MouseDrawCursor && Menu::GetSingleton()->GetSettings().UseHardwareCursor) {
		const auto* window = ImGui::GetMainViewport();
		const float themeScale = Menu::GetSingleton()->GetTheme().Cursor.Scale;
		const float scale = (themeScale > 0.0f ? themeScale : 1.0f) * ImGui::GetStyle().MouseCursorScale / Util::GetScreenScaleRatio().y;
		if (HardwareCursor::Publish(static_cast<HWND>(window->PlatformHandleRaw), ImGui::GetMouseCursor(), scale))
			io.MouseDrawCursor = false;
	} else {
		HardwareCursor::Hide();
	}

	if (auto* menu = Menu::GetSingleton();
		menu && menu->GetSettings().Theme.UseCustomCursor && Util::CursorLoader::GetLoadedCount() > 0) {
		Util::CursorLoader::DrawCustomCursor(*menu);
	}

	ImGui::Render();

	ImGuiRenderer::RenderDrawData(ImGui::GetDrawData());
}

void OverlayRenderer::RenderFirstTimeSetupOverlay()
{
	if (HomePageRenderer::ShouldShowFirstTimeSetup()) {
		HomePageRenderer::RenderFirstTimeSetupDialog();
	}
}
