#include "ABTesting.h"

#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/Clocks.h"
#include "Utils/Format.h"
#include "Utils/PerfUtils.h"
#include "Utils/UI.h"

#include <algorithm>
#include <format>
#include <imgui.h>

#define I18N_KEY_PREFIX "feature.perf_overlay."

namespace
{
	// A frame is an outlier above this many times the recent median, or above the fixed limit
	constexpr float kOutlierMultiplier = 3.0f;
	constexpr float kOutlierMs = 100.0f;
	constexpr std::size_t kRecentFrames = 30;
	constexpr std::size_t kMinRecentFrames = 10;

	// How far a comparison can be trusted
	constexpr std::uint32_t kReliableFrames = 100;
	constexpr float kReliableSeconds = 10.0f;
	constexpr float kReliableValidPercent = 80.0f;
	constexpr std::uint32_t kMarginalFrames = 30;
	constexpr float kMarginalSeconds = 5.0f;
}

void ABResults::Add(Variant& a_variant, Sample a_sample)
{
	a_variant.seconds += a_sample.frameMs / 1000.0f;

	recent.push_back(a_sample.frameMs);
	if (recent.size() > kRecentFrames)
		recent.erase(recent.begin());
	if (recent.size() >= kMinRecentFrames && (a_sample.frameMs > Util::Median(recent) * kOutlierMultiplier || a_sample.frameMs > kOutlierMs))
		++a_variant.excluded;
	else
		a_variant.samples.push_back(a_sample);
}

ABTestingManager* ABTestingManager::GetSingleton()
{
	static ABTestingManager singleton;
	return &singleton;
}

void ABTestingManager::Use(bool a_test)
{
	// The overlay shows the results, so a variant's settings don't switch it off.
	auto& showOverlay = globals::menu->GetSettings().ShowPerformanceOverlay;
	const bool shown = showOverlay;
	globals::state->LoadFromJson(a_test ? testSettings : userSettings);
	showOverlay = shown;

	usingTest = a_test;
	lastSwap = Util::ClockTicks();
}

void ABTestingManager::Enable()
{
	logger::info("Starting A/B testing: the current settings (B, TEST) against the saved ones (A, USER), {} seconds each.", interval);

	auto& showOverlay = globals::menu->GetSettings().ShowPerformanceOverlay;
	const bool shown = showOverlay;
	testSettings = nlohmann::json::object();
	globals::state->SaveToJson(testSettings);
	globals::state->Load();
	userSettings = nlohmann::json::object();
	globals::state->SaveToJson(userSettings);
	showOverlay = shown;

	differences = Util::FileSystem::DiffJson(userSettings, testSettings);
	std::erase_if(differences, [](const SettingsDiffEntry& entry) { return entry.path == "/Version"; });
	for (auto& entry : differences) {
		// "/Feature/Setting" reads as "Feature.Setting"
		entry.path.erase(0, 1);
		std::ranges::replace(entry.path, '/', '.');
	}

	results = {};
	summary.reset();
	enabled = true;
	Use(true);
}

void ABTestingManager::Disable()
{
	logger::info("Ending A/B testing, back to the tested settings.");
	enabled = false;
	Summarise();
	Use(true);
}

float ABTestingManager::SecondsLeft() const
{
	return static_cast<float>(interval - Util::TicksToMs(Util::ClockTicks() - lastSwap) / 1000.0);
}

void ABTestingManager::Update()
{
	if (!enabled)
		return;

	if (SecondsLeft() < 0.0f) {
		Summarise();
		Use(!usingTest);
		logger::info("A/B test: now variant {}", usingTest ? "B (TEST)" : "A (USER)");
	}

	globals::profiler->KeepActive();
	// The frame's own time. The overlay shows a mean over its update interval, which would hide outliers and mix the variants.
	results.Add(usingTest ? results.b : results.a,
		{ .frameMs = globals::features::performanceOverlay.metrics.frameMs, .passesMs = globals::profiler->GetTotalTimeMs() });
}

void ABTestingManager::Summarise()
{
	const auto& a = results.a;
	const auto& b = results.b;
	if (a.samples.empty() || b.samples.empty())
		return;

	const auto times = [&](float ABResults::Sample::* a_time) {
		const auto values = [&](const ABResults::Variant& a_variant) {
			std::vector<float> v;
			v.reserve(a_variant.samples.size());
			for (const auto& sample : a_variant.samples)
				v.push_back(sample.*a_time);
			return v;
		};
		const auto valuesA = values(a);
		const auto valuesB = values(b);
		return Summary::Times{ Util::Mean(valuesA), Util::Mean(valuesB), Util::Median(valuesA), Util::Median(valuesB) };
	};
	summary = Summary{
		.passes = times(&ABResults::Sample::passesMs),
		.frame = times(&ABResults::Sample::frameMs),
		.valid = static_cast<std::uint32_t>(a.samples.size() + b.samples.size()),
		.excluded = a.excluded + b.excluded,
		.seconds = a.seconds + b.seconds,
	};
}

void ABTestingManager::DrawSettingsUI()
{
	if (ImGui::SliderInt(T(TKEY("ab_test_interval"), "A/B Test Interval"), &interval, 0, 10)) {
		if (enabled && interval == 0)
			Disable();
		else if (!enabled && interval > 0)
			Enable();
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("ab_test_interval_tooltip"),
				"A/B Testing compares two configurations by automatically swapping between them.\n"
				"Workflow: Configure your test settings, then enable A/B testing.\n"
				"- Variant B (TEST) = Your current settings when you enable testing\n"
				"- Variant A (USER) = Your previously saved user configuration\n"
				"Testing starts with Variant B, then swaps every N seconds.\n"
				"Set to 0 to disable and restore TEST settings."));
	}
}

void ABTestingManager::DrawOverlayUI()
{
	if (!enabled)
		return;

	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * Util::GetUIScale();
	ImGui::SetNextWindowBgAlpha(0.85f);
	ImGui::SetNextWindowPos(ImVec2(pos, pos));
	if (!ImGui::Begin("A/B Testing", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
		ImGui::End();
		return;
	}

	auto* i18n = I18n::GetSingleton();
	const char* variant = usingTest ? T(TKEY("ab_variant_b"), "Variant B (TEST)") : T(TKEY("ab_variant_a"), "Variant A (USER)");
	ImGui::TextUnformatted(i18n->Format(TKEY("ab_time_left"), { { "variant", variant }, { "seconds", std::format("{:.1f}", std::max(0.0f, SecondsLeft())) } }, "{variant} : {seconds}s left").c_str());

	if (!differences.empty()) {
		ImGui::Separator();
		constexpr std::size_t kMaxListed = 10;
		if (differences.size() <= kMaxListed) {
			Util::Text::Info("%s", T(TKEY("ab_changes"), "Changes from USER:"));
			for (const auto& entry : differences)
				ImGui::BulletText("%s: %.30s -> %.30s", entry.path.c_str(), entry.aValue.c_str(), entry.bValue.c_str());
		} else {
			Util::Text::Info("%s", i18n->Format(TKEY("ab_change_count"), { { "count", std::to_string(differences.size()) } }, "{count} settings changed").c_str());
		}
	}
	ImGui::End();
}

void ABTestingManager::DrawResults()
{
	if (!summary)
		return;
	const auto& theme = globals::menu->GetTheme();
	const ImVec4 good = theme.StatusPalette.SuccessColor;
	const ImVec4 marginal = theme.StatusPalette.Warning;
	const ImVec4 bad = theme.StatusPalette.Error;
	auto* i18n = I18n::GetSingleton();

	const std::uint32_t frames = summary->valid + summary->excluded;
	const float validPercent = 100.0f * static_cast<float>(summary->valid) / static_cast<float>(frames);
	const bool reliable = summary->valid >= kReliableFrames && summary->seconds >= kReliableSeconds && validPercent >= kReliableValidPercent;
	const bool usable = summary->valid >= kMarginalFrames && summary->seconds >= kMarginalSeconds;
	ImGui::PushStyleColor(ImGuiCol_Text, reliable ? good : usable ? marginal :
																	bad);
	ImGui::Text(T(TKEY("ab_test_summary"), "Test Duration: %.1f seconds | Valid Frames: %d/%d (%.1f%%) | Excluded: %d"),
		summary->seconds, static_cast<int>(summary->valid), static_cast<int>(frames), validPercent, static_cast<int>(summary->excluded));
	ImGui::PopStyleColor();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		const auto whole = [](float a_value) { return std::format("{:.0f}", a_value); };
		Util::DrawColoredMultiLineTooltip({
			{ i18n->Format(TKEY("ab_excluded_tooltip"), { { "times", whole(kOutlierMultiplier) }, { "ms", whole(kOutlierMs) } },
				  "Frames over {times}x the median or {ms} ms are left out: shader compiles and the settings' load at a swap."),
				theme.Palette.Text },
			{ i18n->Format(TKEY("ab_reliable"), { { "frames", std::to_string(kReliableFrames) }, { "seconds", whole(kReliableSeconds) }, { "percent", whole(kReliableValidPercent) } },
				  "Reliable: at least {frames} frames, {seconds} s and {percent}% of the frames valid"),
				good },
			{ i18n->Format(TKEY("ab_marginal"), { { "frames", std::to_string(kMarginalFrames) }, { "seconds", whole(kMarginalSeconds) } },
				  "Marginal: at least {frames} frames and {seconds} s"),
				marginal },
			{ T(TKEY("ab_unreliable"), "Too little data for a reliable result"), bad },
		});
	}

	ImGui::BeginGroup();
	if (ImGui::BeginTable("ABTestResults", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX)) {
		ImGui::TableSetupColumn(T(TKEY("ab_column_time"), "Time"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_a_mean"), "A Avg"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_b_mean"), "B Avg"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_mean_delta"), "Delta"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_a_median"), "A Median"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_b_median"), "B Median"));
		ImGui::TableSetupColumn(T(TKEY("ab_column_median_delta"), "Median Delta"));
		ImGui::TableHeadersRow();

		// Coloured by how the value compares: below zero is faster
		const auto cell = [&](const std::string& a_text, float a_difference) {
			ImGui::TableNextColumn();
			ImGui::TextColored(a_difference < 0.0f ? good : a_difference > 0.0f ? bad :
																				  theme.Palette.Text,
				"%s", a_text.c_str());
		};
		const auto pair = [&](float a_a, float a_b) {
			cell(Util::FormatMilliseconds(a_a), a_a - a_b);
			cell(Util::FormatMilliseconds(a_b), a_b - a_a);
			cell(Util::FormatDeltaWithPercent(a_a, a_b), a_b - a_a);
		};
		const auto row = [&](const char* a_label, const Summary::Times& a_times) {
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(a_label);
			pair(a_times.meanA, a_times.meanB);
			pair(a_times.medianA, a_times.medianB);
		};
		row(T(TKEY("summary_passes"), "CS Passes:"), summary->passes);
		row(T(TKEY("summary_total"), "Total:"), summary->frame);
		ImGui::EndTable();
	}
	ImGui::EndGroup();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		const auto fps = [](float a_ms) { return std::format("{:.1f}", Util::CalcFPS(a_ms)); };
		ImGui::TextUnformatted(i18n->Format(TKEY("ab_results_tooltip"), { { "a", fps(summary->frame.meanA) }, { "b", fps(summary->frame.meanB) } },
									   "A (USER): the saved settings, {a} FPS on average.\n"
									   "B (TEST): the settings the test started with, {b} FPS on average.\n"
									   "Delta is B - A, so B is faster where it is negative. The faster value is green.\n"
									   "CS Passes is the GPU time of Community Shaders' passes, Total the whole frame's time.\n"
									   "The median is less sensitive to single long frames than the average.")
				.c_str());
	}

	ImGui::Separator();
	if (Util::Button(showDifferences ? T(TKEY("ab_hide_differences"), "Hide Settings Diff") : T(TKEY("ab_show_differences"), "Show Settings Diff")))
		showDifferences = !showDifferences;
	ImGui::SameLine();
	const bool clear = Util::Button(T(TKEY("ab_clear_results"), "Clear A/B Test Results"));

	if (showDifferences) {
		ImGui::TextUnformatted(T(TKEY("ab_differences_header"), "Differences between USER (A) and TEST (B) configs:"));
		if (differences.empty()) {
			ImGui::TextUnformatted(T(TKEY("ab_no_differences"), "No setting changes detected between USER (A) and TEST (B) configs."));
		} else if (ImGui::BeginTable("ABSettingsDiffTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
			ImGui::TableSetupColumn(T(TKEY("ab_column_setting_path"), "Setting Path"));
			ImGui::TableSetupColumn(T(TKEY("ab_column_a_value"), "A Value"));
			ImGui::TableSetupColumn(T(TKEY("ab_column_b_value"), "B Value"));
			ImGui::TableHeadersRow();
			for (const auto& entry : differences) {
				for (const auto* text : { &entry.path, &entry.aValue, &entry.bValue }) {
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(text->c_str());
				}
			}
			ImGui::EndTable();
		}
		ImGui::Separator();
	}

	if (clear) {
		// A running test goes on from here
		results = {};
		summary.reset();
	}
}

#undef I18N_KEY_PREFIX
