#include "AdvancedSettingsRenderer.h"
#include "CSEditor/Browser/BrowserWidgets.h"
#include "Snapshot/EngineReads.h"

#include <algorithm>
#include <format>
#include <functional>
#include <future>
#include <imgui.h>
#include <imgui_stdlib.h>
#include <memory>

#include "CSEditor/EditorWindow.h"
#include "FeatureIssues.h"
#include "Features/PerformanceOverlay/ABTesting/ABTesting.h"
#include "Fonts.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/MenuIcons.h"
#include "RenderGraph/Mode.h"
#include "ShaderCache.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/PresentationClock.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/Format.h"
#include "Utils/GameThread.h"
#include "Utils/MenuState.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"
#include "Vram/Debug.h"
#include "Vram/VramLedger.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/MemoryWindow.h"

namespace
{
	namespace Ids = SettingsSectionIds;

	// Setting labels the Settings page search matches, per section; keep in step with the widgets below
	constexpr SettingsSearchEntry kSearchIndex[] = {
		// Shaders & Cache (compiler controls)
		{ Ids::kShadersCache, "menu.advanced.dump_shaders", "Dump Shaders" },
		{ Ids::kShadersCache, "menu.advanced.clear_shader_cache", "Clear Shader Cache" },
		// Developer
		{ Ids::kDeveloper, "menu.advanced.enable_developer_mode", "Enable Developer Mode" },
		{ Ids::kDeveloper, "menu.advanced.enable_file_watcher", "Enable File Watcher" },
		{ Ids::kDeveloper, "menu.advanced.dump_feature_defaults", "Dump All Feature Defaults to JSON" },
		{ Ids::kDeveloper, "menu.advanced.statistics", "Statistics" },
		{ Ids::kDeveloper, "menu.advanced.frame_annotations", "Frame Annotations" },
		{ Ids::kDeveloper, "menu.advanced.half_precision", "Half Precision (Partial Precision)" },
		{ Ids::kDeveloper, "menu.advanced.shader_store_limit", "Shader Store Size Limit" },
		{ Ids::kDeveloper, "menu.advanced.avoid_flow_control", "Avoid Flow Control" },
		// Logging
		{ Ids::kLogging, "menu.advanced.log_level", "Log Level" },
		{ Ids::kLogging, "menu.advanced.shader_defines", "Shader Defines" },
		{ Ids::kLogging, "menu.advanced.dump_ini_settings", "Dump Ini Settings" },
		{ Ids::kLogging, "menu.advanced.open_logs", "Open Logs" },
		// Shader Debug
		{ Ids::kShaderDebug, "menu.advanced.replace_original_shaders", "Replace Original Shaders" },
		{ Ids::kShaderDebug, "menu.advanced.enable_shader_blocking", "Enable Shader Blocking" },
		{ Ids::kActiveShaders, "menu.advanced.active_shaders", "Active Shaders" },
		// Simulation
		{ Ids::kSimulation, "menu.advanced.simulation_decoupled", "Decouple NPC Simulation" },
		{ Ids::kSimulation, "menu.advanced.simulation_rate", "NPC Simulation Rate" },
		{ Ids::kSimulation, "menu.advanced.motion_interpolation", "Motion Interpolation" },
		// Testing (the A/B testing label is not translated)
		{ Ids::kTesting, nullptr, "A/B Test Interval" },
		{ Ids::kTesting, "menu.advanced.test_conditions", "Test Conditions" },
		// Disable at Boot
		{ Ids::kDisableAtBoot, "menu.settings.disabled_only", "Disabled only" },
	};

	/** @brief Clipboard text describing an active shader: type, class, descriptor and key. */
	std::string DescribeShader(const SIE::ShaderCache::ActiveShaderInfo& shader)
	{
		return std::format("Type: {}\nClass: {}\nDescriptor: 0x{:X}\nKey: {}",
			magic_enum::enum_name(shader.shaderType).data(),
			magic_enum::enum_name(shader.shaderClass).data(),
			shader.descriptor,
			shader.key);
	}

	constexpr double kStoreUsageRefreshSeconds = 5.0;
	constexpr double kBytesPerMB = 1024.0 * 1024.0;

	/// Location and size of the shader store, with its size limit.
	void DrawShaderStoreDetails(SIE::ShaderCache* a_cache)
	{
		// Measuring walks the whole store, so it runs on the blocking lane every few seconds instead of in the frame. The result
		// is shared with the job, which nothing waits for.
		static SIE::ShaderCache::ShaderStoreUsage usage;
		static std::future<SIE::ShaderCache::ShaderStoreUsage> pendingUsage;
		static double lastRefresh = -kStoreUsageRefreshSeconds;
		const double now = ImGui::GetTime();
		if (pendingUsage.valid() && pendingUsage.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			usage = pendingUsage.get();
		if (!pendingUsage.valid() && now - lastRefresh >= kStoreUsageRefreshSeconds) {
			const auto measuring = std::make_shared<std::promise<SIE::ShaderCache::ShaderStoreUsage>>();
			pendingUsage = measuring->get_future();
			if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "shader store usage",
					[a_cache, promise = measuring] { promise->set_value(a_cache->GetShaderStoreUsage()); }))
				pendingUsage = {};
			lastRefresh = now;
		}

		ImGui::SeparatorText(T("menu.advanced.shader_store", "Shader Store"));
		ImGui::TextDisabled("%s", I18n::GetSingleton()->Format("menu.advanced.shader_store_location", { { "path", usage.path } }, "Location: {path}").c_str());
		ImGui::TextDisabled("%s", I18n::GetSingleton()->Format("menu.advanced.shader_store_usage",
														  { { "count", std::to_string(usage.artifacts) },
															  { "size", std::format("{:.0f}", static_cast<double>(usage.bytes) / kBytesPerMB) },
															  { "cap", std::format("{:.0f}", static_cast<double>(usage.maxBytes) / kBytesPerMB) } },
														  "Stored: {count} shaders, {size} MB (limit {cap} MB)")
									  .c_str());

		auto limitMB = static_cast<int>(globals::state->shaderStoreMaxMB.load(std::memory_order_relaxed));
		if (ImGui::SliderInt(T("menu.advanced.shader_store_limit", "Shader Store Size Limit"), &limitMB,
				static_cast<int>(State::kShaderStoreMinMB), static_cast<int>(State::kShaderStoreMaxMB), "%d MB", ImGuiSliderFlags_AlwaysClamp))
			globals::state->shaderStoreMaxMB.store(static_cast<uint32_t>(limitMB), std::memory_order_relaxed);
		Util::HoverTip(T("menu.advanced.shader_store_limit_tooltip",
			"Applies at the next start. Shaders that no setup uses any more are deleted first, then the longest unused. "
			"Shaders used in the last few starts are always kept, even over this limit. "
			"Keep several builds' worth if you switch branches or feature sets."));
	}
}

std::span<const SettingsSearchEntry> AdvancedSettingsRenderer::GetSearchIndex()
{
	return kSearchIndex;
}

void AdvancedSettingsRenderer::RenderCompilerSection()
{
	auto shaderCache = globals::shaderCache;
	Util::SectionCard card("##ShaderCompiler", ICON_TI_SETTINGS, T("menu.settings.section_compiler", "Compiler"));

	bool useDump = shaderCache->IsDump();
	if (ImGui::Checkbox(T("menu.advanced.dump_shaders", "Dump Shaders"), &useDump)) {
		shaderCache->SetDump(useDump);
	}
	Util::SettingHint(T("menu.advanced.dump_shaders_tooltip", "Dump shaders at startup. This should be used only when reversing shaders. Normal users don't need this."));
}

void AdvancedSettingsRenderer::RenderSimulationSection()
{
	Util::SectionCard card("##Simulation", ICON_TI_SETTINGS, T("menu.advanced.simulation", "Simulation Lane"));
	{
		// Lockstep (Graphics API's Multithreaded engine off) runs the engine's own order whatever the setting says.
		const bool lockstep = RenderGraph::Mode::Lockstep();
		const Util::DisableGuard disable(lockstep);
		bool decoupled = Simulation::Setting() == Simulation::Variant::Lane;
		if (ImGui::Checkbox(T("menu.advanced.simulation_decoupled", "Decouple NPC Simulation"), &decoupled))
			Simulation::SetSetting(decoupled ? Simulation::Variant::Lane : Simulation::Variant::EngineUpdate);
		Util::SettingHint(T("menu.advanced.simulation_decoupled_hint",
			"Steps non-player characters, physics, scripts and the world at the rate below, while your character, the camera, input and "
			"menus update as fast as the game runs. Many animating characters then no longer slow down your own updates. "
			"Turn it off to step everything together, as the game does without Community Shaders. A change takes a restart."));
		if (lockstep)
			Util::SettingHint(T("menu.advanced.simulation_lockstep_hint", "Off while Multithreaded engine is off (Graphics API)."));
	}
	{
		const Util::DisableGuard disable(Simulation::Running() != Simulation::Variant::Lane);
		auto rate = static_cast<int>(Simulation::Lane::GetRate());
		if (ImGui::SliderInt(T("menu.advanced.simulation_rate", "NPC Simulation Rate"), &rate, static_cast<int>(Simulation::Lane::kRateMin),
				static_cast<int>(Simulation::Lane::kRateMax), "%d Hz", ImGuiSliderFlags_AlwaysClamp))
			Simulation::Lane::SetRate(static_cast<std::uint32_t>(rate));
		Util::SettingHint(T("menu.advanced.simulation_rate_hint",
			"How many times a second non-player characters and the world are stepped when decoupled. Higher is smoother and costs more."));
	}

	namespace Presentation = Snapshot::PresentationClock;
	const bool native = Presentation::Available();
	{
		const Util::DisableGuard disable(!native || Presentation::Overridden());
		bool interpolate = Presentation::Overridden() ? Presentation::Effective() : Presentation::Setting();
		if (ImGui::Checkbox(T("menu.advanced.motion_interpolation", "Motion Interpolation"), &interpolate))
			Presentation::SetSetting(interpolate);
		Util::SettingHint(T("menu.advanced.motion_interpolation_hint",
			"Native renderer only. Moves things smoothly between game updates: each frame shows the camera, your character, other "
			"characters, physics objects, lights, grass bending and scrolling textures blended between their last two updates, instead "
			"of jumping at each update. The cost is a small delay: your character and the camera's position are shown one game update "
			"late, and other characters and physics one NPC simulation step late. Mouse and gamepad look stay immediate."));
	}
	if (!native)
		ImGui::TextDisabled("%s", T("menu.advanced.motion_interpolation_native_only", "Needs the native renderer."));
	else if (Presentation::Overridden())
		ImGui::TextDisabled("%s", T("menu.advanced.motion_interpolation_overridden", "Set by CS_MOTION_INTERP for this session."));

	if (Util::DebugSection section; section) {
		if (!native) {
			ImGui::TextDisabled("%s", T("menu.advanced.motion_debug_native_only", "Motion interpolation runs with the native renderer only."));
			return;
		}
		ImGui::Text(T("menu.advanced.motion_debug_state", "Blending now: %s, clock resets: %llu"),
			Presentation::Active() ? T("menu.advanced.motion_debug_yes", "yes") : T("menu.advanced.motion_debug_no", "no (off, paused, a menu or a cut)"),
			static_cast<unsigned long long>(Presentation::Resets()));
		const auto drawClock = [](const char* a_format, Presentation::Clock a_clock) {
			const auto stats = Presentation::GetStats(a_clock);
			ImGui::Text(a_format, stats.periodMs, stats.delayMs, stats.marginMs, stats.alpha, static_cast<unsigned long long>(stats.samples),
				static_cast<unsigned long long>(stats.anchors), static_cast<unsigned long long>(stats.lateRenders));
		};
		drawClock(T("menu.advanced.motion_debug_main_clock",
					  "Player and camera clock: period %.2f ms, delay %.2f ms, margin %.2f ms, alpha %.2f; %llu samples, %llu anchors, %llu late renders"),
			Presentation::Clock::Main);
		drawClock(T("menu.advanced.motion_debug_lane_clock",
					  "NPC and physics clock: period %.2f ms, delay %.2f ms, margin %.2f ms, alpha %.2f; %llu samples, %llu anchors, %llu late renders"),
			Presentation::Clock::Lane);
		const auto held = [](Presentation::Held a_kind) { return static_cast<unsigned long long>(Presentation::HeldCount(a_kind)); };
		ImGui::Text(T("menu.advanced.motion_debug_held", "Blending: rows %llu, palette blocks %llu, lights %llu, grass bodies %llu, texture transforms %llu"),
			held(Presentation::Held::Rows), held(Presentation::Held::Palettes), held(Presentation::Held::Lights), held(Presentation::Held::Grass),
			held(Presentation::Held::TextureTransforms));
		ImGui::TextDisabled("%s", T("menu.advanced.motion_debug_input_hint", "The mouse and gamepad source is in Camera Latency Fix's Debug section."));
	}
}

void AdvancedSettingsRenderer::RenderLoggingSection()
{
	auto shaderCache = globals::shaderCache;

	// Log Level selection
	spdlog::level::level_enum logLevel = globals::state->GetLogLevel();
	// In spdlog level order; each entry explains what that level writes
	const std::pair<const char*, const char*> levels[] = {
		{ T("menu.advanced.log_level_trace", "Trace"), T("menu.advanced.log_level_trace_tooltip", "Everything, down to per-frame detail. Logs grow quickly and the game may slow down. Also turns on Developer Mode.") },
		{ T("menu.advanced.log_level_debug", "Debug"), T("menu.advanced.log_level_debug_tooltip", "Extra detail for tracking down a problem. Also turns on Developer Mode.") },
		{ T("menu.advanced.log_level_info", "Info"), T("menu.advanced.log_level_info_tooltip", "Normal startup and status messages, plus everything below. The default.") },
		{ T("menu.advanced.log_level_warn", "Warn"), T("menu.advanced.log_level_warn_tooltip", "Problems Community Shaders worked around, plus errors.") },
		{ T("menu.advanced.log_level_err", "Error"), T("menu.advanced.log_level_err_tooltip", "Only failures, such as a shader that did not compile.") },
		{ T("menu.advanced.log_level_critical", "Critical"), T("menu.advanced.log_level_critical_tooltip", "Only failures that stop Community Shaders from working.") },
		{ T("menu.advanced.log_level_off", "Off"), T("menu.advanced.log_level_off_tooltip", "Nothing is written to the log.") },
	};
	const int currentLevel = std::clamp(static_cast<int>(logLevel), 0, static_cast<int>(std::size(levels)) - 1);
	if (ImGui::BeginCombo(T("menu.advanced.log_level", "Log Level"), levels[currentLevel].first)) {
		for (int i = 0; i < static_cast<int>(std::size(levels)); ++i) {
			const bool selected = i == currentLevel;
			if (Util::Selectable(levels[i].first, selected))
				globals::state->SetLogLevel(static_cast<spdlog::level::level_enum>(i));
			Util::HoverTip(levels[i].second);
			if (selected)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	Util::HoverTip(T("menu.advanced.log_level_tooltip", "Log level. Trace is most verbose. Default is info. Debug and Trace also enable Developer Mode."));

	// Shader Defines input
	// SetDefines normalizes the string, so the buffer is only reloaded while the input is idle.
	static std::string shaderDefines;
	static bool editingDefines = false;
	if (!editingDefines)
		shaderDefines = globals::state->GetDefinesString();
	ImGui::InputText(T("menu.advanced.shader_defines", "Shader Defines"), &shaderDefines);
	editingDefines = ImGui::IsItemActive();
	if (ImGui::IsItemDeactivatedAfterEdit()) {
		globals::state->SetDefines(shaderDefines);
		shaderCache->Clear();
	}
	Util::HoverTip(T("menu.advanced.shader_defines_tooltip", "Defines for Shader Compiler. Semicolon \";\" separated. Clear with space. Rebuild shaders after making change. Compute Shaders require a restart to recompile."));

	ImGui::Spacing();

	if (Util::LabeledButton("##DumpIni", Icons::TI(ICON_TI_FILE_EXPORT), T("menu.advanced.dump_ini_settings", "Dump Ini Settings")))
		Util::DumpSettingsOptions();
	if (const auto logPath = Util::PathHelpers::GetLogPath(); !logPath.empty()) {
		ImGui::SameLine();
		if (Util::LabeledButton("##OpenLogs", Icons::TI(MenuIcons::kLogs), T("menu.advanced.open_logs", "Open Logs")))
			ShellExecuteA(NULL, "open", logPath.string().c_str(), NULL, NULL, SW_SHOWNORMAL);
	}
}

void AdvancedSettingsRenderer::RenderShaderDebugSection()
{
	auto state = globals::state;

	Util::DrawSectionHeader(T("menu.advanced.replace_original_shaders", "Replace Original Shaders"));

	if (ImGui::BeginTable("##ReplaceToggles", 3, ImGuiTableFlags_SizingStretchSame)) {
		globals::state->ForEachShaderTypeWithIndex([&](auto type, int classIndex) {
			ImGui::TableNextColumn();

			if (!(SIE::ShaderCache::IsSupportedShader(type) || state->IsDeveloperMode())) {
				ImGui::BeginDisabled();
				ImGui::Checkbox(std::format("{}", magic_enum::enum_name(type)).c_str(), &state->enabledClasses[classIndex]);
				ImGui::EndDisabled();
			} else
				ImGui::Checkbox(std::format("{}", magic_enum::enum_name(type)).c_str(), &state->enabledClasses[classIndex]);
		});
		ImGui::EndTable();
	}

	if (!state->IsDeveloperMode())
		return;

	ImGui::Spacing();
	Util::DrawSectionHeader(T("menu.advanced.replace_shader_stages", "Replace Shader Stages"));
	if (ImGui::BeginTable("##ReplaceStages", 3, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextColumn();
		ImGui::Checkbox(T("menu.advanced.vertex", "Vertex"), &state->enableVShaders);
		Util::HoverTip(T("menu.advanced.vertex_tooltip",
			"Replace Vertex Shaders. "
			"When false, will disable the custom Vertex Shaders for the types above. "
			"For developers to test whether CS shaders match vanilla behavior. "));

		ImGui::TableNextColumn();
		ImGui::Checkbox(T("menu.advanced.pixel", "Pixel"), &state->enablePShaders);
		Util::HoverTip(T("menu.advanced.pixel_tooltip",
			"Replace Pixel Shaders. "
			"When false, will disable the custom Pixel Shaders for the types above. "
			"For developers to test whether CS shaders match vanilla behavior. "));

		ImGui::TableNextColumn();
		ImGui::Checkbox(T("menu.advanced.compute", "Compute"), &state->enableCShaders);
		Util::HoverTip(T("menu.advanced.compute_tooltip",
			"Replace Compute Shaders. "
			"When false, will disable the custom Compute Shaders for the types above. "
			"For developers to test whether CS shaders match vanilla behavior. "));
		ImGui::EndTable();
	}

	ImGui::Spacing();
	auto& menuSettings = globals::menu->GetSettings();
	Util::CheckboxTip(T("menu.advanced.enable_shader_blocking", "Enable Shader Blocking"), &menuSettings.EnableShaderBlocking, T("menu.advanced.enable_shader_blocking_tooltip", "Enables hotkeys to cycle through and block individual shaders for debugging purposes."));
	if (menuSettings.EnableShaderBlocking) {
		ImGui::Indent();
		ImGui::TextDisabled("%s", T("menu.advanced.shader_block_keys_moved", "Set the Block Previous and Block Next keys under Keybindings."));
		ImGui::Unindent();
	}
}

void AdvancedSettingsRenderer::RenderActiveShadersSection()
{
	auto shaderCache = globals::shaderCache;
	if (!globals::state->IsDeveloperMode()) {
		ImGui::TextDisabled("%s", T("menu.advanced.active_shaders_needs_dev", "Enable Developer Mode to list the active shaders."));
		return;
	}

	if (!shaderCache->blockedKey.empty()) {
		// Create a visually distinct box for the blocked shader info with rounded corners and border
		const float scale = Util::GetUIScale();
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, ThemeManager::Constants::BLOCKED_SHADER_BOX_ROUNDING * scale);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, ImGui::GetStyle().WindowBorderSize);
		ImVec4 blockedBgColor = Util::Colors::GetError();
		blockedBgColor.w = ThemeManager::Constants::BLOCKED_SHADER_BOX_BG_ALPHA;
		ImGui::PushStyleColor(ImGuiCol_ChildBg, blockedBgColor);

		float maxHeight = ImGui::GetContentRegionAvail().y * ThemeManager::Constants::BLOCKED_SHADER_BOX_MAX_HEIGHT_RATIO;
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(FLT_MAX, maxHeight));
		if (ImGui::BeginChild("##BlockedShaderInfo", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
			Util::Text::Error(T("menu.advanced.shader_blocking_active", "Shader Blocking Active"));
			ImGui::SameLine();
			if (ImGui::SmallButton(T("menu.advanced.stop_blocking", "Stop Blocking##Section"))) {
				shaderCache->DisableShaderBlocking();
			}

			ImGui::Text(T("menu.advanced.blocked_shader", "Blocked: %s"), shaderCache->blockedKey.c_str());

			// Try to get more details from active shaders
			auto activeShaders = shaderCache->GetActiveShaders();
			for (const auto& shader : activeShaders) {
				if (shader.key == shaderCache->blockedKey) {
					ImGui::Text(T("menu.advanced.shader_type_label", "Type: %s"), magic_enum::enum_name(shader.shaderType).data());
					ImGui::Text(T("menu.advanced.shader_class_label", "Class: %s"), magic_enum::enum_name(shader.shaderClass).data());
					ImGui::Text(T("menu.advanced.shader_descriptor", "Descriptor: 0x%X"), shader.descriptor);

					// Add button to copy shader info to clipboard
					ImGui::PushID(shader.key.c_str());
					auto copyInfoLabel = std::format("{}##BlockedShader", T("menu.advanced.copy_info", "Copy Info"));
					if (ImGui::SmallButton(copyInfoLabel.c_str())) {
						ImGui::SetClipboardText(DescribeShader(shader).c_str());
					}
					ImGui::PopID();
					if (ImGui::IsItemHovered()) {
						Util::HoverTip(T("menu.advanced.copy_info_tooltip", "Copy complete shader information including cache path to clipboard"));
					}

					break;
				}
			}
		}
		ImGui::EndChild();

		ImGui::PopStyleVar(2);   // ChildRounding, ChildBorderSize
		ImGui::PopStyleColor();  // ChildBg
	}

	ImGui::Spacing();
	// Get fresh active shaders data for accurate count and table
	auto activeShaders = shaderCache->GetActiveShaders();
	uint32_t totalDrawCalls = 0;
	for (const auto& shader : activeShaders) {
		totalDrawCalls += shader.drawCalls;
	}
	ImGui::TextDisabled("%s", I18n::GetSingleton()->Format("menu.advanced.active_shaders_count",
													  { { "count", std::to_string(activeShaders.size()) }, { "draws", std::to_string(totalDrawCalls) } },
													  "{count} shaders, {draws} draw calls this frame")
								  .c_str());

	// Static variables to maintain table filter state
	static std::string filterText;
	static int searchColumn = 0;        // 0 = All Columns, then one per column: Type, Class, Descriptor, Frame %, Key
	static size_t sortColumn = 3;       // Default sort by Frame % (draw calls)
	static bool sortAscending = false;  // Descending by default (highest usage first)

	struct ShaderRow
	{
		SIE::ShaderCache::ActiveShaderInfo shader;
		uint32_t totalDrawCalls;
	};

	std::vector<ShaderRow> shaderRows;
	for (const auto& shader : activeShaders) {
		shaderRows.push_back({ shader, totalDrawCalls });
	}

	// Build column configurations
	std::vector<Util::TableColumnConfig<ShaderRow>> columns = {
		{ T("menu.advanced.column_type", "Type"), T("menu.advanced.column_type_tooltip", "Shader type"), [](const ShaderRow& row) {
			 return std::string(magic_enum::enum_name(row.shader.shaderType));
		 } },
		{ T("menu.advanced.column_class", "Class"), T("menu.advanced.column_class_tooltip", "Shader class"), [](const ShaderRow& row) {
			 return std::string(magic_enum::enum_name(row.shader.shaderClass));
		 } },
		{ T("menu.advanced.column_descriptor", "Descriptor"), T("menu.advanced.column_descriptor_tooltip", "Shader descriptor"), [](const ShaderRow& row) {
			 return std::format("0x{:X}", row.shader.descriptor);
		 } },
		{ T("menu.advanced.column_frame_pct", "Frame %"), T("menu.advanced.column_frame_pct_tooltip", "Percentage of draw calls this frame"), [](const ShaderRow& row) {
			 float percentage = Util::CalculatePercentage(static_cast<float>(row.shader.drawCalls), static_cast<float>(row.totalDrawCalls));
			 return Util::FormatPercent(percentage);
		 } },
		{ T("menu.advanced.column_key", "Key"), T("menu.advanced.column_key_tooltip", "Shader key"), [](const ShaderRow& row) {
			 return row.shader.key;
		 } }
	};

	// Row click callbacks
	auto onRowLeftClick = [shaderCache](const ShaderRow& row) {
		if (row.shader.key == shaderCache->blockedKey) {
			shaderCache->DisableShaderBlocking();
		} else {
			shaderCache->blockedKey = row.shader.key;
			logger::info("Blocking shader: {}", row.shader.key);
		}
	};

	auto onRowRightClick = [shaderCache](const ShaderRow& row) {
		ImGui::SetClipboardText(DescribeShader(row.shader).c_str());
	};
	auto getRowTooltip = [shaderCache](const ShaderRow& row) {
		std::string clickAction = (row.shader.key == shaderCache->blockedKey) ? T("menu.advanced.click_to_unblock", "Left-click to unblock this shader") : T("menu.advanced.click_to_block", "Left-click to block this shader");
		auto shaderType = magic_enum::enum_name(row.shader.shaderType);
		auto shaderClass = magic_enum::enum_name(row.shader.shaderClass);

		return std::vformat(T("menu.advanced.shader_row_tooltip", "Type: {}\nClass: {}\nDescriptor: 0x{:X}\nKey: {}\n\n{}"), std::make_format_args(
																																 shaderType,
																																 shaderClass,
																																 row.shader.descriptor,
																																 row.shader.key,
																																 clickAction));
	};

	// Define function to extract filterable fields (for TableFilterState)
	auto getFilterableFields = [](const ShaderRow& row) -> std::vector<std::string> {
		return {
			std::string(magic_enum::enum_name(row.shader.shaderType)),                                                                         // Type
			std::string(magic_enum::enum_name(row.shader.shaderClass)),                                                                        // Class
			std::format("0x{:X}", row.shader.descriptor),                                                                                      // Descriptor
			Util::FormatPercent(Util::CalculatePercentage(static_cast<float>(row.shader.drawCalls), static_cast<float>(row.totalDrawCalls))),  // Frame %
			row.shader.key                                                                                                                     // Key
		};
	};

	// Define sorting comparators (customSorts parameter)
	std::vector<std::function<bool(const ShaderRow&, const ShaderRow&, bool)>> sorters = {
		// Type - string sort
		[](const ShaderRow& a, const ShaderRow& b, bool ascending) {
			std::string aVal = std::string(magic_enum::enum_name(a.shader.shaderType));
			std::string bVal = std::string(magic_enum::enum_name(b.shader.shaderType));
			return ascending ? (aVal < bVal) : (aVal > bVal);
		},
		// Class - string sort
		[](const ShaderRow& a, const ShaderRow& b, bool ascending) {
			std::string aVal = std::string(magic_enum::enum_name(a.shader.shaderClass));
			std::string bVal = std::string(magic_enum::enum_name(b.shader.shaderClass));
			return ascending ? (aVal < bVal) : (aVal > bVal);
		},
		// Descriptor - numeric sort
		[](const ShaderRow& a, const ShaderRow& b, bool ascending) {
			return ascending ? (a.shader.descriptor < b.shader.descriptor) : (a.shader.descriptor > b.shader.descriptor);
		},
		// Frame % - numeric sort
		[](const ShaderRow& a, const ShaderRow& b, bool ascending) {
			float aPercent = Util::CalculatePercentage(static_cast<float>(a.shader.drawCalls), static_cast<float>(a.totalDrawCalls));
			float bPercent = Util::CalculatePercentage(static_cast<float>(b.shader.drawCalls), static_cast<float>(b.totalDrawCalls));
			return ascending ? (aPercent < bPercent) : (aPercent > bPercent);
		},
		// Key - string sort
		[](const ShaderRow& a, const ShaderRow& b, bool ascending) {
			return ascending ? (a.shader.key < b.shader.key) : (a.shader.key > b.shader.key);
		}
	};

	// Create filter state
	Util::TableFilterState<ShaderRow> filterState(getFilterableFields);

	// Initialize filter state from existing variables
	filterState.filterText = filterText;
	filterState.searchColumn = searchColumn;

	// Define input events for row interactions
	std::vector<Util::TableInputEvent<ShaderRow>> inputEvents = {
		// Left-click to block/unblock shader
		{ Util::TableInputEventType::MouseClick, onRowLeftClick, "", 0 },
		// Right-click context menu for copying info
		{ Util::TableInputEventType::ContextMenu, onRowRightClick, T("menu.advanced.copy_info", "Copy Info"), 1 }
	};

	// Render the table with all configurations
	Util::ShowInteractiveTable<ShaderRow>(
		"##ActiveShadersTable",
		columns,
		shaderRows,
		sortColumn,
		sortAscending,
		sorters,
		filterState,
		inputEvents,
		getRowTooltip,
		nullptr,
		nullptr,
		0.0f);

	// Update static variables with modified filter state
	filterText = filterState.filterText;
	searchColumn = filterState.searchColumn;
}

void AdvancedSettingsRenderer::RenderDeveloperSection()
{
	auto shaderCache = globals::shaderCache;
	auto state = globals::state;

	if (!ImGui::BeginTable("##DeveloperLayout", 2, ImGuiTableFlags_SizingStretchSame))
		return;
	ImGui::TableNextColumn();
	if (ImGui::Checkbox(T("menu.advanced.enable_developer_mode", "Enable Developer Mode"), &state->enableDeveloperMode)) {
		logger::info("Developer Mode {}", state->enableDeveloperMode ? "enabled" : "disabled");
	}
	Util::HoverTip(T("menu.advanced.enable_developer_mode_tooltip",
		"Unlocks developer-only options and tooling. "
		"Also enabled automatically when Log Level is debug or trace. "
		"Use at your own risk."));
	if (!state->enableDeveloperMode && state->GetLogLevel() <= spdlog::level::debug) {
		ImGui::TextDisabled("%s", T("menu.advanced.developer_mode_via_log_level",
									  "Currently active because Log Level is debug/trace."));
	}

	ImGui::Spacing();

	bool useFileWatcher = shaderCache->UseFileWatcher();
	if (ImGui::Checkbox(T("menu.advanced.enable_file_watcher", "Enable File Watcher"), &useFileWatcher)) {
		shaderCache->SetFileWatcher(useFileWatcher);
	}
	Util::HoverTip(T("menu.advanced.enable_file_watcher_tooltip",
		"Automatically recompile shaders on file change. "
		"Intended for developing."));

	if (Util::LabeledButton("##DumpDefaults", Icons::TI(ICON_TI_FILE_EXPORT), T("menu.advanced.dump_feature_defaults", "Dump All Feature Defaults to JSON"))) {
		if (const auto path = state->DumpFeatureDefaults(); !path.empty())
			Util::FileHelpers::OpenWithShell(path);
	}
	Util::HoverTip(T("menu.advanced.dump_feature_defaults_tooltip",
		"Writes every feature's built-in default settings to FeatureDefaults.json and opens it. "
		"Defaults come from the running build; Baseline packs and your edits are not included."));

	// Engine object addresses, for attaching a debugger; each button copies its address
	ImGui::Spacing();
	DrawShaderStoreDetails(shaderCache);

	Util::SeparatorTextWithFont(T("menu.advanced.addresses", "Addresses"), Menu::FontRole::Subheading);
	{
		auto Renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
		auto BSShaderAccumulator = *CS_ENGINE_READ(Accumulator, Other, globals::game::currentAccumulator).get();
		auto RendererShadowState = CS_ENGINE_READ(ShadowState, Other, globals::game::shadowState);
		ADDRESS_NODE(Renderer);
		ADDRESS_NODE(BSShaderAccumulator);
		ADDRESS_NODE(RendererShadowState);
	}

	// The shader compiler flags share a card on the right
	ImGui::TableNextColumn();
	if (BrowserUI::BeginCard("##CompilerFlags", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY)) {
		ImGui::SeparatorText(T("menu.advanced.compiler_flags", "Shader Compiler Flags"));
		Util::CheckboxTip(T("menu.advanced.frame_annotations", "Frame Annotations"), &globals::state->frameAnnotations, T("menu.advanced.frame_annotations_tooltip", "Enable detailed frame annotations for debugging render passes and draw calls."));

		// Half-precision (partial precision) shader compile flag
		bool partialPrecision = globals::state->enablePartialPrecision.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.advanced.half_precision", "Half Precision (Partial Precision)"), &partialPrecision)) {
			globals::state->enablePartialPrecision.store(partialPrecision, std::memory_order_relaxed);
			// Force a recompile so the flag actually takes effect on subsequent shader builds.
			globals::shaderCache->Clear();
		}
		Util::HoverTip(T("menu.advanced.half_precision_tooltip",
			"Adds D3DCOMPILE_PARTIAL_PRECISION to the shader compiler flags.\n"
			"Lets fxc downgrade unmarked float ops to FP16 where it can prove safety, "
			"on top of the existing min16float type hints.\n"
			"On FP16-capable GPUs (Pascal+ / GCN+ / Skylake+) this can halve register "
			"pressure and double ALU throughput, but it can also introduce minor visual "
			"differences in shaders that haven't been audited for precision sensitivity.\n"
			"Toggling this clears the shader cache and triggers a full recompile."));

		// Avoid flow control compiler flag (transient — not saved to config because the
		// right setting depends on the current scene, not the user).
		bool avoidFlowControl = globals::state->enableAvoidFlowControl.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.advanced.avoid_flow_control", "Avoid Flow Control"), &avoidFlowControl)) {
			globals::state->enableAvoidFlowControl.store(avoidFlowControl, std::memory_order_relaxed);
			// Force a recompile so the flag actually takes effect on subsequent shader builds.
			globals::shaderCache->Clear();
		}
		Util::HoverTip(T("menu.advanced.avoid_flow_control_tooltip",
			"Adds D3DCOMPILE_AVOID_FLOW_CONTROL to the shader compiler flags.\n"
			"Forces fxc to flatten branches into predicated ops rather than emitting "
			"dynamic flow control. Often a win for short branch bodies and uniformly-"
			"taken branches; usually a loss for long divergent branches that vanilla "
			"flow control would skip entirely.\n"
			"Resets every launch. Toggling this clears the shader cache and triggers a "
			"full recompile."));
	}
	ImGui::EndChild();
	ImGui::EndTable();

	// Build statistics are niche, so they come last

	if (ImGui::TreeNodeEx(T("menu.advanced.statistics", "Statistics"))) {
		std::string shaderStatsString = shaderCache->GetShaderStatsString();
		ImGui::Text("%s", std::vformat(T("menu.advanced.shader_compiler_stats", "Shader Compiler : {}"), std::make_format_args(shaderStatsString)).c_str());

		// Derived parallelism metrics are computed lazily on demand and only shown
		// once compilation has completed to avoid per-frame analysis while compiling.
		if (!shaderCache->IsCompiling()) {
			auto parallelism = shaderCache->GetParallelismStats();
			if (parallelism.has_value()) {
				const auto& p = parallelism.value();
				ImGui::Spacing();
				ImGui::TextDisabled(T("menu.advanced.parallelism_header", "Parallelism (derived from %zu compiled tasks)"), p.sampleCount);
				Util::HoverTip(T("menu.advanced.parallelism_tooltip_1", "Computed lazily from the last completed build."));
				ImGui::Text("%s", T("menu.advanced.parallelism_tooltip_2", "Only evaluated when this Statistics section is open."));
				ImGui::Text(T("menu.advanced.work_metric", "Work (W, sum of task wall times): %s"), Util::FormatDuration(p.workMs).c_str());
				Util::HoverTip(T("menu.advanced.work_tooltip_1", "Total compile work: sum of all per-shader wall-clock compile times."));
				ImGui::Text("%s", T("menu.advanced.work_tooltip_2", "This is not CPU time; it is accumulated task elapsed time."));
				ImGui::Text("%s", T("menu.advanced.work_tooltip_3", "Equivalent serial time on one worker if overhead stayed the same."));
				ImGui::Text(T("menu.advanced.span_metric", "Span (S, longest): %s"), Util::FormatDuration(p.spanMs).c_str());
				Util::HoverTip(T("menu.advanced.span_tooltip_1", "Critical-path lower bound, approximated by the single slowest shader."));
				ImGui::Text("%s", T("menu.advanced.span_tooltip_2", "Even infinite cores cannot finish faster than this."));
				ImGui::Text(T("menu.advanced.makespan_metric", "Makespan (T_p): %s"), Util::FormatDuration(p.makespanMs).c_str());
				Util::HoverTip(T("menu.advanced.makespan_tooltip", "Observed wall-clock duration for the full shader build."));
				ImGui::Text(T("menu.advanced.queue_wait_metric", "Queue wait (avg/max): %s / %s"),
					Util::FormatDuration(p.avgQueueWaitMs).c_str(),
					Util::FormatDuration(p.maxQueueWaitMs).c_str());
				Util::HoverTip(T("menu.advanced.queue_wait_tooltip_1", "Time spent waiting in the ready queue before a worker started compilation."));
				ImGui::Text("%s", T("menu.advanced.queue_wait_tooltip_2", "Useful for identifying scheduler-induced delay separate from compile cost."));
				ImGui::Text(T("menu.advanced.avg_parallelism_metric", "Average parallelism (W/S): %.2fx"), p.avgParallelism);
				Util::HoverTip(T("menu.advanced.avg_parallelism_tooltip_1", "Average useful concurrency in this workload."));
				ImGui::Text("%s", T("menu.advanced.avg_parallelism_tooltip_2", "Roughly the worker count where adding more cores gives diminishing returns."));
				ImGui::Text(T("menu.advanced.infinite_core_efficiency_metric", "Infinite-core efficiency (S/T_p): %.1f%%"), 100.0 * p.infiniteCoreEfficiency);
				Util::HoverTip(T("menu.advanced.infinite_core_efficiency_tooltip_1", "How close runtime is to the infinite-core lower bound."));
				// Passed as the format on purpose: the translated strings carry an escaped percent sign
				ImGui::TextUnformatted(T("menu.advanced.infinite_core_efficiency_tooltip_2", "100% means T_p == S."));
				ImGui::Text(T("menu.advanced.infinite_core_gap_metric", "Infinite-core gap: %.1f%%"), p.infiniteCoreGapPercent);
				Util::HoverTip(T("menu.advanced.infinite_core_gap_tooltip_1", "Distance from ideal infinite-core time."));
				ImGui::Text("%s", T("menu.advanced.infinite_core_gap_tooltip_2", "Defined as 100 * (1 - S / T_p). Lower is better."));

				ImGui::Spacing();
				ImGui::TextDisabled("%s", T("menu.advanced.infinite_core_efficiency", "Infinite-core efficiency"));
				float efficiency = static_cast<float>(std::clamp(p.infiniteCoreEfficiency, 0.0, 1.0));
				double efficiencyPercent = 100.0 * p.infiniteCoreEfficiency;
				std::string efficiencyProgress = std::vformat(T("menu.advanced.efficiency_progress", "{:.1f}% efficient / {:.1f}% gap"), std::make_format_args(efficiencyPercent, p.infiniteCoreGapPercent));
				ImGui::ProgressBar(efficiency, ImVec2(-1.0f, 0.0f), efficiencyProgress.c_str());

				ImGui::Spacing();
				ImGui::TextDisabled("%s", T("menu.advanced.relative_durations", "Relative durations (normalized)"));
				double maxMs = std::max({ p.workMs, p.spanMs, p.makespanMs, 1.0 });
				auto drawRelativeBar = [maxMs](const char* label, double value) {
					float ratio = static_cast<float>(std::clamp(value / maxMs, 0.0, 1.0));
					ImGui::TextUnformatted(label);
					ImGui::SameLine();
					std::string duration = Util::FormatDuration(value);
					double percent = 100.0 * ratio;
					std::string progressText = std::vformat(T("menu.advanced.relative_bar_format", "{} ({:.1f}%)"), std::make_format_args(duration, percent));
					ImGui::ProgressBar(ratio, ImVec2(-1.0f, 0.0f), progressText.c_str());
				};
				drawRelativeBar(T("menu.advanced.span_label", "Span (S)"), p.spanMs);
				drawRelativeBar(T("menu.advanced.makespan_label", "Makespan (T_p)"), p.makespanMs);
				drawRelativeBar(T("menu.advanced.work_label", "Work (W)"), p.workMs);
			}
		}

		// Top-3 slowest shaders from the last build
		auto topSlow = shaderCache->GetTopSlowTasks(3);
		if (!topSlow.empty()) {
			ImGui::Spacing();
			ImGui::TextDisabled(T("menu.advanced.top_slowest_shaders", "Top %zu Slowest Shaders (last build)"), topSlow.size());
			for (size_t i = 0; i < topSlow.size(); ++i) {
				const auto& rec = topSlow[i];
				ImGui::Text(T("menu.advanced.shader_slow_entry", "#%zu  %s  (weight %d)"), i + 1,
					Util::FormatDuration(rec.elapsedMs).c_str(), rec.priority);
				ImGui::SameLine();
				ImGui::TextDisabled("%s", rec.key.c_str());
				if (ImGui::IsItemHovered()) {
					Util::HoverTip(rec.key.c_str());
				}
				// Allow copying the full key with a right-click
				if (ImGui::BeginPopupContextItem(std::format("##slowcopy{}", i).c_str())) {
					if (ImGui::MenuItem(T("menu.advanced.copy_key", "Copy key"))) {
						ImGui::SetClipboardText(rec.key.c_str());
					}
					ImGui::EndPopup();
				}
			}
		}

		ImGui::TreePop();
	}
}

/**
 * @brief True while in a loaded game (not the main menu) with a menu open, the things the console needs. The ImGui frame may run off
 * the main thread, so the main menu comes from the menu event flags, not the UI's menu map.
 */
static bool CanRunConsoleCommands()
{
	auto ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton());
	auto player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
	return ui && !ui->menuStack.empty() && !Util::MenuState::Open(Util::MenuState::Menu::Main) && player && player->GetParentCell();
}

void AdvancedSettingsRenderer::RunTestConditions()
{
	// Console commands and the engine state they read run on the game thread.
	GameThread::Write(GameWrite::kTestConditions, [] {
		if (!CanRunConsoleCommands())
			return;
		RE::Console::ExecuteCommand("player.setav speedmult 1000");
		RE::Console::ExecuteCommand("tgm");
		RE::Console::ExecuteCommand("tcl");
		EditorWindow::GetSingleton()->PauseTime();
		RE::Console::ExecuteCommand("set gamehour to 12");
		RE::Console::ExecuteCommand("coc whiterun");
		RE::Console::ExecuteCommand("fw 81a");
	});
}

const char* AdvancedSettingsRenderer::GetTestConditionsTooltip()
{
	return T("menu.advanced.test_conditions_tooltip",
		"Sets up the player for testing by running these console commands:\n"
		"  player.setav speedmult 1000 - move very fast\n"
		"  tgm - god mode\n"
		"  tcl - no collision (fly through the world)\n"
		"  set gamehour to 12 - noon, with time paused\n"
		"  coc whiterun - teleport to Whiterun\n"
		"  fw 81a - force weather 81A\n"
		"Only runs in a loaded game (not the main menu) while a menu is open.");
}

namespace
{
	// tai and tcl are toggles, so they run once per loaded game; a repeat press must not undo them.
	bool freezeTogglesApplied = false;
}

void AdvancedSettingsRenderer::ResetDevelopmentConditionsState()
{
	freezeTogglesApplied = false;
}

void AdvancedSettingsRenderer::RunDevelopmentConditions()
{
	// As RunTestConditions: on the game thread, which also owns freezeTogglesApplied.
	GameThread::Write(GameWrite::kDevelopmentConditions, [] {
		auto player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
		if (!player || !player->GetParentCell())
			freezeTogglesApplied = false;
		if (!CanRunConsoleCommands())
			return;
		RE::Console::ExecuteCommand("player.setav speedmult 500");
		if (!freezeTogglesApplied) {
			RE::Console::ExecuteCommand("tai");
			// prid 14 selects the player (form ID 0x14) so tcl cannot act on a leftover console selection
			RE::Console::ExecuteCommand("prid 14");
			RE::Console::ExecuteCommand("tcl");
			freezeTogglesApplied = true;
		}
		EditorWindow::GetSingleton()->PauseTime();
		RE::Console::ExecuteCommand("set gamehour to 12");
		RE::Console::ExecuteCommand("fw 81a");
		// Stops the idle auto-vanity camera from orbiting the player
		if (auto* vanityDelay = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("fAutoVanityModeDelay:Camera")))
			vanityDelay->data.f = 99999.0f;
	});
}

const char* AdvancedSettingsRenderer::GetDevelopmentConditionsTooltip()
{
	return T("menu.advanced.development_conditions_tooltip",
		"Freezes the world for development and agent use, without moving the player:\n"
		"  player.setav speedmult 500 - move fast\n"
		"  tai - disable AI\n"
		"  tcl - no collision\n"
		"  timescale 0 - time paused\n"
		"  set gamehour to 12 - noon\n"
		"  fw 81a - force weather 81A\n"
		"  fAutoVanityModeDelay - stops the idle camera spin\n"
		"Only runs in a loaded game (not the main menu) while a menu is open.");
}

void AdvancedSettingsRenderer::RenderTestingSection()
{
	// A/B Testing settings
	auto* abTestingManager = ABTestingManager::GetSingleton();
	abTestingManager->DrawSettingsUI();

	// Developer mode: the issue tests and the one-click test scene
	if (globals::state->IsDeveloperMode()) {
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();
		FeatureIssues::Test::DrawDeveloperModeTestingUI();

		ImGui::Spacing();
		if (Util::Button(T("menu.advanced.vram_attribution", "VRAM Attribution")))
			RenderGraphMemory::OpenWindow();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("menu.advanced.vram_attribution_tooltip",
				"Every D3D11 and render graph resource with its owner and size, by owner, source or heap, reconciled against the driver's "
				"heap usage."));
		ImGui::SameLine();
		if (Util::Button(T("menu.advanced.vram_dump", "Dump VRAM Attribution"))) {
			const auto path = Vram::WriteJson(::Switches::Directory());
			if (path.empty())
				logger::warn("[VRAM] Could not write the VRAM attribution dump");
			else
				logger::info("[VRAM] Wrote VRAM attribution to {}", path.string());
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("menu.advanced.vram_dump_tooltip",
				"Writes every resource, heap and reconciliation line as JSON next to the Community Shaders log, for comparing runs."));
		ImGui::SameLine();
		if (Vram::Debug::Enabled())
			ImGui::TextUnformatted(T("menu.advanced.vram_debug_on", "VRAM debug mode is on"));
		else
			ImGui::TextDisabled("%s", T("menu.advanced.vram_debug_off", "Set CS_VRAM_DEBUG=1 and restart to list the render graph's device memory by call site"));

		ImGui::Spacing();
		if (Util::LabeledButton("##TestConditions", Icons::TI(MenuIcons::kTestScene), T("menu.advanced.test_conditions", "Test Conditions")))
			RunTestConditions();
		Util::AddTooltip(GetTestConditionsTooltip());

		if (Util::LabeledButton("##DevelopmentConditions", Icons::TI(MenuIcons::kTestScene), T("menu.advanced.development_conditions", "Development Conditions")))
			RunDevelopmentConditions();
		Util::AddTooltip(GetDevelopmentConditionsTooltip());
	}
}
