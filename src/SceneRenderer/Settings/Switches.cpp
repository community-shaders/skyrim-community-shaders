// Switches: what the startup log and the captures say of DCLF's switches.
#include "SceneRenderer/Settings/Switches.h"

#include "Utils/SwitchTable.h"
#include "Utils/Switches.h"

#include <Windows.h>

#include <algorithm>
#include <cwchar>
#include <string_view>
#include <vector>

namespace SceneRenderer
{
	namespace
	{
		using SwitchRegistry::Kind;

		/** @brief Calls a_row(row, value) for every switch of DCLF that is set. */
		template <class Row>
		void ForEachSet(Row&& a_row)
		{
			for (const auto& row : SwitchRegistry::kSwitches)
				if (row.name.starts_with("CS_DCLF"))
					if (const auto value = ::Switches::Value(row.name); !value.empty())
						a_row(row, value);
		}

		void Append(std::string& a_text, std::string_view a_separator, std::string_view a_part)
		{
			if (!a_text.empty())
				a_text += a_separator;
			a_text += a_part;
		}

		/** @brief The names in CommunityShaders-DCLF.ini, and the CS_DCLF* ones in the environment, that are no switch. */
		std::string UnknownNames()
		{
			auto names = ::Switches::IniNames();
			if (auto* block = GetEnvironmentStringsW()) {
				for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1) {
					const std::wstring_view pair(p);
					const auto wideName = pair.substr(0, pair.find(L'='));
					if (!wideName.starts_with(L"CS_DCLF"))
						continue;
					std::string name;  // switch names are ASCII
					for (const wchar_t c : wideName)
						name.push_back(static_cast<char>(c));
					if (std::ranges::find(names, name) == names.end())
						names.push_back(std::move(name));
				}
				FreeEnvironmentStringsW(block);
			}
			std::string text;
			for (const auto& name : names)
				if (!SwitchRegistry::Known(name))
					Append(text, ", ", name);
			return text;
		}
	}

	bool AnyObserverSwitch()
	{
		// The shader build's switch does not count, since it is on by default.
		bool any = false;
		ForEachSet([&](const SwitchRegistry::Row& a_row, const std::string& a_value) {
			any = any || ((a_row.kind == Kind::Parity || a_row.kind == Kind::Diagnostic) && a_row.name != "CS_DCLF_SHADER_DEBUG" && a_value != "0");
		});
		return any;
	}

	std::string ReducedFeatures()
	{
		std::string text;
		ForEachSet([&](const SwitchRegistry::Row& a_row, const std::string& a_value) {
			if (fmt::format("|{}|", a_row.reduced).contains(fmt::format("|{}|", a_value)))
				Append(text, ", ", fmt::format("{}={}", a_row.name, a_value));
		});
		return text;
	}

	std::string SwitchSummary()
	{
		// Grouped by kind, so a run's features, checks and probes read apart at a glance.
		constexpr std::pair<Kind, std::string_view> kGroups[] = {
			{ Kind::Feature, "features" }, { Kind::Parity, "parity" }, { Kind::Diagnostic, "diagnostics" }, { Kind::Test, "test" }
		};
		std::string text;
		for (const auto& [kind, label] : kGroups) {
			std::string group;
			ForEachSet([&, wanted = kind](const SwitchRegistry::Row& a_row, const std::string& a_value) {
				if (a_row.kind == wanted)
					Append(group, ", ", fmt::format("{}={}", a_row.name, a_value));
			});
			if (!group.empty())
				Append(text, "; ", fmt::format("{}: {}", label, group));
		}
		if (const auto unknown = UnknownNames(); !unknown.empty())
			Append(text, "; ", fmt::format("UNKNOWN (read by nothing): {}", unknown));
		return text.empty() ? std::string("none set") : text;
	}
}
