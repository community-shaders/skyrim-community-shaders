#if defined(ORG_MODULE_SERVICES_HAS_DXC)

// volk must precede every Vulkan header in this translation unit.
#	include <rhi_interop_vulkan.h>

#	include "RenderGraph/ProgramBuild.h"

#	include "State.h"
#	include "Utils/D3D.h"

#	include <algorithm>
#	include <string>
#	include <string_view>
#	include <vector>

namespace RenderGraph::ProgramBuild
{
	namespace
	{
		/** @brief Tags a resolved define list with the State defines revision it was made at. RefreshDefines reads and removes it. */
		constexpr std::wstring_view kRevisionDefine = L"CS_ORG_DEFINES_REVISION";

		bool SameDefine(const std::pair<std::wstring, std::wstring>& a_wide, const std::pair<std::string, std::string>& a_narrow)
		{
			return std::ranges::equal(a_wide.first, a_narrow.first, [](wchar_t a, char b) { return a == static_cast<unsigned char>(b); }) &&
			       std::ranges::equal(a_wide.second, a_narrow.second, [](wchar_t a, char b) { return a == static_cast<unsigned char>(b); });
		}
	}

	Defines WithCommonDefines(const Defines& a_own, const wchar_t* a_target)
	{
		// Read before the defines, so a change in between leaves an older tag, which RefreshDefines brings up to date.
		const std::uint64_t revision = globals::state->GetDefinesRevision();
		Defines defines = a_own;
		const auto has = [&](const std::wstring& a_name) {
			return std::ranges::any_of(defines, [&](const auto& a_define) { return a_define.first == a_name; });
		};
		// Defines are ASCII.
		const auto wide = [](std::string_view a_text) { return std::wstring(a_text.begin(), a_text.end()); };
		const auto add = [&](std::wstring a_name, std::wstring a_value) {
			if (!has(a_name))
				defines.emplace_back(std::move(a_name), std::move(a_value));
		};
		std::vector<std::string> ownNames;
		for (const auto& [name, value] : a_own) {
			std::string& narrow = ownNames.emplace_back();
			for (const wchar_t c : name)
				narrow.push_back(static_cast<char>(c));
		}
		const std::vector<std::string_view> explicitNames(ownNames.begin(), ownNames.end());
		for (const auto& [name, value] : Util::GetCommonShaderDefines(explicitNames))
			add(wide(name), wide(value));
		const std::wstring_view target = a_target ? a_target : L"";
		if (target.starts_with(L"cs_"))
			add(L"COMPUTESHADER", L"");
		else if (target.starts_with(L"vs_"))
			add(L"VSHADER", L"");
		else if (target.starts_with(L"ps_"))
			add(L"PSHADER", L"");
		add(L"WINPC", L"");
		add(L"DX11", L"");
		std::erase_if(defines, [](const auto& a_define) { return a_define.first == kRevisionDefine; });
		defines.emplace_back(std::wstring(kRevisionDefine), std::to_wstring(revision));
		return defines;
	}

	Defines RefreshDefines(const Defines& a_defines)
	{
		const auto tag = std::ranges::find_if(a_defines, [](const auto& a_define) { return a_define.first == kRevisionDefine; });
		if (tag == a_defines.end())
			return a_defines;
		std::uint64_t from = 0;
		for (const wchar_t c : tag->second)
			from = c >= L'0' && c <= L'9' ? from * 10 + static_cast<std::uint64_t>(c - L'0') : from;
		Defines defines;
		defines.reserve(a_defines.size());
		for (const auto& define : a_defines)
			if (define.first != kRevisionDefine)
				defines.push_back(define);
		const std::uint64_t now = globals::state->GetDefinesRevision();
		if (from == now)
			return defines;
		const auto before = globals::state->GetDefinesAt(from);
		const auto current = globals::state->GetDefinesAt(now);
		if (!before || !current)
			return defines;
		// Drop the defines of before, then add the current ones a stage does not set itself, as WithCommonDefines adds them.
		// A stage's own define equal to one of before is dropped with them.
		std::erase_if(defines, [&](const auto& a_define) {
			return std::ranges::any_of(*before, [&](const auto& a_old) { return SameDefine(a_define, a_old); });
		});
		for (const auto& [name, value] : *current) {
			const std::wstring wideName(name.begin(), name.end());
			if (std::ranges::none_of(defines, [&](const auto& a_define) { return a_define.first == wideName; }))
				defines.emplace_back(wideName, std::wstring(value.begin(), value.end()));
		}
		return defines;
	}
}

#endif
