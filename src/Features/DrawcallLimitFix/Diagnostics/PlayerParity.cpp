#if !defined(CS_NO_DCLF_DIAGNOSTICS)

#	include "PlayerParity.h"
#	include "SceneRenderer/EngineAccess/SceneClock.h"
#	include "Snapshot/EngineReads.h"

#	include "Features/DrawcallLimitFix/Diagnostics/Scene/SceneObservers.h"
#	include "Features/DrawcallLimitFix/SceneRendererNames.h"
#	include "I18n/I18n.h"
#	include "Plugin.h"
#	include "RenderGraph/Async/EventQueue.h"
#	include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#	include "SceneRenderer/Observe/Hooks.h"
#	include "SceneRenderer/Observe/MirrorEvents.h"
#	include "SceneRenderer/Observe/Observation.h"
#	include "SceneRenderer/Scene/Model/SceneMirror.h"
#	include "Utils/FileSystem.h"
#	include "Utils/Format.h"
#	include "Utils/UI.h"

#	include <imgui.h>

#	include <atomic>
#	include <chrono>
#	include <filesystem>
#	include <fstream>
#	include <map>
#	include <tuple>

namespace DCLF::Diagnostics::PlayerParity
{
	namespace
	{
		std::atomic<bool> requested{ false };  // the menu's
		Arm active;                            // set by the game half
		std::atomic<bool> resetPending{ false };
		std::atomic<bool> clearPending{ false };

		// Coordinator thread. The key is the reference, or the object for one that references share, then record type and fields.
		struct Table
		{
			std::map<std::tuple<std::uintptr_t, std::uint8_t, std::uint32_t>, std::size_t> index;
			std::vector<std::vector<std::uint32_t>> referencesOf;
			Offenders offenders;
			bool dirty = false;
		} table;
		RenderGraph::Frame::EventQueue<std::uint32_t, 64> formsToName;
		RenderGraph::Frame::EventQueue<std::pair<std::uint32_t, OffenderName>, 64> namesFound;
		std::atomic<std::shared_ptr<const Offenders>> published{ std::make_shared<const Offenders>() };

		constexpr std::size_t kExampleChars = 400;
		// One noisy writer must not grow the table without bound.
		constexpr std::size_t kMaxOffenders = 4096;

		void Restart()
		{
			table = {};
			table.offenders.sessionFrame = SceneRenderer::SceneClock::Step();
			table.dirty = true;
		}

		const char* TypeName(std::uint8_t a_type)
		{
			return a_type == kEvicted ? "subtree" : SceneMirror::kTypeNames[a_type];
		}

		std::string FieldNames(std::uint8_t a_type, std::uint32_t a_fields)
		{
			return a_type == kEvicted ? "left the world with no detach DCLF sees" : MirrorFieldNames(a_type, a_fields);
		}

		/** @brief By the form ID's load order index, so it works for a reference that is no longer loaded. */
		std::string PluginOfId(std::uint32_t a_form)
		{
			auto* handler = CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton());
			if (!handler || !a_form)
				return {};
			const auto index = a_form >> 24;
			const RE::TESFile* file = index == 0xFE ? handler->LookupLoadedLightModByIndex(static_cast<std::uint16_t>((a_form >> 12) & 0xFFF)) :
			                          index == 0xFF ? nullptr :
			                                          handler->LookupLoadedModByIndex(static_cast<std::uint8_t>(index));
			return file ? std::string(file->GetFilename()) : index == 0xFF ? "created in game" :
			                                                                 "?";
		}

		OffenderName NameOf(std::uint32_t a_form)
		{
			OffenderName named;
			named.plugin = PluginOfId(a_form);
			auto* reference = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_form);
			if (!reference) {
				named.reference = fmt::format("{:08X} (not loaded now)", a_form);
				return named;
			}
			if (const auto* last = reference->GetFile(-1); last && named.plugin != last->GetFilename())
				named.lastPlugin = last->GetFilename();
			const auto* base = reference->GetBaseObject();
			const char* name = base ? base->GetName() : nullptr;
			named.reference = fmt::format("{:08X} ({}{}{}{}{})", a_form, base ? RE::FormTypeToString(base->GetFormType()) : "?", base ? fmt::format(" {:08X}", base->GetFormID()) : "",
				name && *name ? " '" : "", name && *name ? name : "", name && *name ? "'" : "");
			return named;
		}
	}

	Arm& Monitor() { return active; }

	void TakeRequest()
	{
		const bool want = requested.load(std::memory_order_relaxed) || Observe().parity;
		if (want == active.On())
			return;
		if (want)
			resetPending.store(true, std::memory_order_release);
		active.Set(want);
		logger::info("[DCLF] compatibility monitor {}", want ? "on: watching for engine state other plugins change with no hook DCLF sees" : "off");
	}

	void Install()
	{
		// One offender per class of the subtree's root: rtti is static data.
		Subscribe<MirrorEvicted>([](const MirrorEvicted& a_event) {
			NoteMissed(a_event.rtti, 0, kEvicted, 0, fmt::format("a {} with {} records under it, {}", a_event.rtti ? a_event.rtti : "?", a_event.records, a_event.what));
		},
			&active);
	}

	void Request(bool a_on) { requested.store(a_on, std::memory_order_relaxed); }
	bool Requested() { return requested.load(std::memory_order_relaxed); }
	bool Active() { return active.On(); }

	bool TakeReset()
	{
		if (!resetPending.exchange(false, std::memory_order_acq_rel))
			return false;
		Restart();
		return true;
	}

	void NoteMissed(const void* a_object, std::uint32_t a_form, std::uint8_t a_type, std::uint32_t a_fields, std::string_view a_example)
	{
		table.dirty = true;
		const auto frame = SceneRenderer::SceneClock::Step();
		// A write to a shared property or alpha shows on every reference whose mesh shares it, so it is one offender.
		const bool shared = a_type == 2 || a_type == 3 || a_type == kEvicted;
		const auto key = std::make_tuple(shared ? reinterpret_cast<std::uintptr_t>(a_object) : a_form, a_type, a_fields);
		if (const auto found = table.index.find(key); found != table.index.end()) {
			auto& offender = table.offenders.entries[found->second];
			++offender.count;
			offender.lastFrame = frame;
			auto& references = table.referencesOf[found->second];
			if (std::find(references.begin(), references.end(), a_form) == references.end()) {
				references.push_back(a_form);
				offender.references = static_cast<std::uint32_t>(references.size());
			}
			return;
		}
		if (table.offenders.entries.size() >= kMaxOffenders) {
			++table.offenders.overflow;
			return;
		}
		table.index.emplace(key, table.offenders.entries.size());
		table.referencesOf.push_back({ a_form });
		auto& offender = table.offenders.entries.emplace_back(Offender{ .form = a_form, .type = a_type, .fields = a_fields, .count = 1, .firstFrame = frame, .lastFrame = frame, .example = std::string(a_example.substr(0, kExampleChars)) });
		if (a_form) {
			offender.name.plugin = PluginOfId(a_form);
			offender.name.reference = fmt::format("{:08X}", a_form);
			formsToName.Push(a_form);
		} else {
			offender.name.plugin = "(none)";
			offender.name.reference = "an object above any reference (a cell's or the world's node)";
		}
		if (a_type == kEvicted)
			logger::warn("[DCLF] compatibility monitor: a {} {}: {}{} <- OFFENDER", TypeName(a_type), FieldNames(a_type, a_fields), a_example,
				a_form ? fmt::format(", reference {:08X} ({})", a_form, offender.name.plugin) : "");
		else
			logger::warn("[DCLF] compatibility monitor: {} {} changed with no hook on an object of reference {:08X} ({}); first: {} <- OFFENDER", TypeName(a_type),
				FieldNames(a_type, a_fields), a_form, a_form ? offender.name.plugin : std::string("no reference"), offender.example);
	}

	void NameOffenders()
	{
		formsToName.Drain([](std::uint32_t a_form) { namesFound.Push({ a_form, NameOf(a_form) }); });
	}

	void NoteCheck()
	{
		if (clearPending.exchange(false, std::memory_order_acq_rel))
			Restart();
		namesFound.Drain([](std::pair<std::uint32_t, OffenderName>&& a_found) {
			for (auto& offender : table.offenders.entries)
				if (offender.form == a_found.first)
					offender.name = a_found.second;
			table.dirty = true;
		});
		++table.offenders.probes;
		// While nothing but the number of checks changes, every 30 are enough.
		if (!table.dirty && table.offenders.probes % 30 != 0)
			return;
		table.dirty = false;
		published.store(std::make_shared<const Offenders>(table.offenders));
		// Cleared while this check ran.
		if (clearPending.load())
			published.store(std::make_shared<const Offenders>());
	}

	std::shared_ptr<const Offenders> Current() { return published.load(std::memory_order_acquire); }
	void Clear()
	{
		// The coordinator's table starts over at the next check, and none comes while the monitor is off.
		clearPending.store(true);
		if (!Active())
			published.store(std::make_shared<const Offenders>());
	}

	ReportResult WriteReport(const std::filesystem::path& a_path)
	{
		std::ofstream out(a_path);
		if (!out)
			return { false, fmt::format("could not write {}", Util::PathHelpers::ToUtf8(a_path)) };

		const auto offenders = Current();
		out << fmt::format("Community Shaders {} (build {}), Drawcall Limit Fix compatibility monitor report\n", Plugin::VERSION.string(), Plugin::BUILD_DESCRIBE);
		out << fmt::format("Game {}; monitor {}; {} checks since frame {}, now frame {}\n\n", REL::Module::get().version().string("."), Active() ? "on" : "off",
			offenders->probes, offenders->sessionFrame, SceneRenderer::SceneClock::Step());
		out << "Each offender is engine state an object's reference holds that changed with no hook DCLF sees (another plugin's write, most\n"
			   "likely): DCLF may draw it stale until something else updates it. The plugin is the reference's; the writer may be any plugin.\n\n";
		out << fmt::format("Offenders: {}{}\n", offenders->entries.size(), offenders->overflow ? fmt::format(" (and {} more past the table's limit)", offenders->overflow) : "");
		for (const auto& offender : offenders->entries) {
			const auto& named = offender.name;
			out << fmt::format("- {} {}: reference {}{}, plugin {}{}; {} checks, frames {}-{}\n  first: {}\n", TypeName(offender.type),
				FieldNames(offender.type, offender.fields), named.reference,
				offender.references > 1 ? fmt::format(" and {} other references sharing it", offender.references - 1) : "", named.plugin,
				named.lastPlugin.empty() ? "" : fmt::format(" (last edited by {})", named.lastPlugin), offender.count, offender.firstFrame, offender.lastFrame, offender.example);
		}
		// A full disk shows only once the last bytes are out.
		out.close();
		if (!out) {
			logger::error("[DCLF] compatibility monitor: writing the report to {} failed", Util::PathHelpers::ToUtf8(a_path));
			return { false, fmt::format("writing {} failed", Util::PathHelpers::ToUtf8(a_path)) };
		}
		logger::info("[DCLF] compatibility monitor: report written to {}", Util::PathHelpers::ToUtf8(a_path));
		return { true, Util::PathHelpers::ToUtf8(a_path) };
	}

#	define I18N_KEY_PREFIX "feature.dclf.compat_monitor."
	void DrawPanel()
	{
		if (!ImGui::TreeNodeEx(T(TKEY("title"), "Compatibility monitor"), ImGuiTreeNodeFlags_DefaultOpen))
			return;
		ImGui::TextWrapped("%s", T(TKEY("intro"),
									 "Watches for changes other plugins make to the scene (node flags, fades, materials, alpha) that Drawcall Limit Fix has no hook for, "
									 "and names each object's reference and plugin. Costs a little CPU while on; it does not change what is drawn."));
		bool on = Requested();
		if (ImGui::Checkbox(T(TKEY("watch"), "Watch for changes other plugins make"), &on))
			Request(on);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("watch_tooltip"), "Each frame compares a slice of the scene with what DCLF holds; a difference no hook explains is an offender. Turning it on starts a fresh list."));
		const auto offenders = Current();
		ImGui::Text(T(TKEY("counts"), "%llu checks, %zu offenders"), static_cast<unsigned long long>(offenders->probes), offenders->entries.size());
		if (Util::Button(T(TKEY("clear"), "Clear")))
			Clear();
		constexpr std::size_t kRows = 200;
		if (!offenders->entries.empty() && ImGui::BeginTable("##dclfOffenders", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
											   ImVec2(0.0f, 300.0f))) {
			ImGui::TableSetupColumn(T(TKEY("plugin"), "Plugin"));
			ImGui::TableSetupColumn(T(TKEY("reference"), "Reference"));
			ImGui::TableSetupColumn(T(TKEY("changed"), "Changed"));
			ImGui::TableSetupColumn(T(TKEY("checks"), "Checks"));
			ImGui::TableSetupColumn(T(TKEY("frames"), "Frames"));
			ImGui::TableHeadersRow();
			for (std::size_t i = 0; i < std::min(kRows, offenders->entries.size()); ++i) {
				const auto& offender = offenders->entries[i];
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(offender.name.plugin.c_str());
				ImGui::TableNextColumn();
				if (offender.references > 1)
					ImGui::Text(T(TKEY("shared_reference"), "%s (+%u sharing it)"), offender.name.reference.c_str(), offender.references - 1);
				else
					ImGui::TextUnformatted(offender.name.reference.c_str());
				ImGui::TableNextColumn();
				ImGui::Text("%s %s", TypeName(offender.type), FieldNames(offender.type, offender.fields).c_str());
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(offender.example.c_str());
				ImGui::TableNextColumn();
				ImGui::Text("%llu", static_cast<unsigned long long>(offender.count));
				ImGui::TableNextColumn();
				ImGui::Text("%u-%u", offender.firstFrame, offender.lastFrame);
			}
			ImGui::EndTable();
		}
		ImGui::TreePop();
	}
}
#	undef I18N_KEY_PREFIX

#endif
