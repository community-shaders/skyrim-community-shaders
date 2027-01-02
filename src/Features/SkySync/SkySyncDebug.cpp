#include "Features/SkySync.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Snapshot/Publication.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.sky_sync."

namespace
{
	const char* PhaseName(RE::Moon::Phases::Phase phase)
	{
		switch (phase) {
		case RE::Moon::Phases::Phase::kFull:
			return T(TKEY("debug_phase_full"), "Full");
		case RE::Moon::Phases::Phase::kWaningGibbous:
			return T(TKEY("debug_phase_waning_gibbous"), "Waning Gibbous");
		case RE::Moon::Phases::Phase::kWaningQuarter:
			return T(TKEY("debug_phase_waning_quarter"), "Waning Quarter");
		case RE::Moon::Phases::Phase::kWaningCrescent:
			return T(TKEY("debug_phase_waning_crescent"), "Waning Crescent");
		case RE::Moon::Phases::Phase::kNewMoon:
			return T(TKEY("debug_phase_new"), "New");
		case RE::Moon::Phases::Phase::kWaxingCrescent:
			return T(TKEY("debug_phase_waxing_crescent"), "Waxing Crescent");
		case RE::Moon::Phases::Phase::kWaxingQuarter:
			return T(TKEY("debug_phase_waxing_quarter"), "Waxing Quarter");
		case RE::Moon::Phases::Phase::kWaxingGibbous:
			return T(TKEY("debug_phase_waxing_gibbous"), "Waxing Gibbous");
		default:
			return T(TKEY("debug_unknown"), "Unknown");
		}
	}
}

void SkySync::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	auto casterName = [](Caster caster) -> const char* {
		switch (caster) {
		case Caster::Sun:
			return T(TKEY("debug_caster_sun"), "Sun");
		case Caster::Masser:
			return "Masser";
		case Caster::Secunda:
			return "Secunda";
		default:
			return T(TKEY("debug_caster_zenith"), "Zenith");
		}
	};

	const auto* current = Snapshot::CurrentBlock<Block>();
	const Block::Debug state = current ? current->debug : Block::Debug{};

	auto drawMoonEntry = [](const char* label, const Block::Debug::MoonLight& moon) {
		const auto& color = moon.color;
		const char* phase = moon.phase ? PhaseName(*moon.phase) : T(TKEY("debug_unknown"), "Unknown");
		ImVec4 swatch = { color.x, color.y, color.z, 1.0f };
		ImGui::ColorButton(label, swatch, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, { ImGui::GetTextLineHeight(), ImGui::GetTextLineHeight() });
		ImGui::SameLine();
		ImGui::Text(T(TKEY("debug_moon_entry"), "%s  [%s]  color (%.3f, %.3f, %.3f, %.3f)"), label, phase, color.x, color.y, color.z, color.w);
	};

	drawMoonEntry("Masser", state.masser);
	drawMoonEntry("Secunda", state.secunda);

	ImGui::Text(T(TKEY("debug_dim"), "Dim: %.3f"), state.horizonDim);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	ImGui::Text(T(TKEY("debug_shadow_target"), "Shadow target: %s"), casterName(state.shadowTarget));
	ImGui::Text(T(TKEY("debug_shadow_dir"), "Shadow dir: (%.2f, %.2f, %.2f)"), state.shadowDirection.x, state.shadowDirection.y, state.shadowDirection.z);
	ImGui::Text(T(TKEY("debug_transition_intensity_factor"), "Transition intensity factor: %.3f"), state.transitionIntensity);
	ImGui::Text(T(TKEY("debug_caster_fade"), "Caster fade: %.3f"), state.casterFade);
	if (state.transition) {
		const float t = *state.transition;
		ImGui::ProgressBar(t, { -1.0f, 0.0f }, "");
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::Text(T(TKEY("debug_transitioning"), "Transitioning %.0f%%"), t * 100.0f);
	} else {
		ImGui::TextDisabled("%s", T(TKEY("debug_no_transition"), "No transition"));
	}
}

#undef I18N_KEY_PREFIX
