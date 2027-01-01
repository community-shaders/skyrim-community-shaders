#pragma once

// No engine types: the CPU tests compile it.

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::CommonDefines
{
	using Defines = std::vector<std::pair<std::wstring, std::wstring>>;
	using Common = std::vector<std::pair<std::string, std::string>>;

	/** @brief Marks a program that takes the common defines. Its value is the stage's target. */
	inline constexpr std::wstring_view kMark = L"CS_ORG_COMMON_DEFINES";

	/** @brief Stands for the features' ImageSpace defines (State::GetImageSpaceDefines), which a mode change turns on or off. Join puts the
	*  current ones in its place. */
	inline constexpr std::wstring_view kImageSpaceFeatures = L"CS_ORG_IMAGESPACE_FEATURES";

	/** @brief Marks a_own to take the common defines at each build, since a program outlives a common list. */
	inline Defines Mark(Defines a_own, std::wstring_view a_target)
	{
		std::erase_if(a_own, [](const auto& a_define) { return a_define.first == kMark; });
		a_own.emplace_back(kMark, a_target);
		return a_own;
	}

	/** @brief A marked program's own defines, then those it does not set itself of a_imageSpace (if asked for), a_common and the stage. An
	*  unmarked list stays as it is. */
	inline Defines Join(Defines a_defines, const Common& a_common, const Common& a_imageSpace)
	{
		const auto mark = std::ranges::find(a_defines, kMark, [](const auto& a_define) { return std::wstring_view(a_define.first); });
		if (mark == a_defines.end())
			return a_defines;
		const std::wstring target = std::move(mark->second);
		a_defines.erase(mark);
		const auto add = [&](std::wstring a_name, std::wstring a_value) {
			if (std::ranges::none_of(a_defines, [&](const auto& a_define) { return a_define.first == a_name; }))
				a_defines.emplace_back(std::move(a_name), std::move(a_value));
		};
		// Defines are ASCII.
		const auto addAll = [&](const Common& a_list) {
			for (const auto& [name, value] : a_list)
				add(std::wstring(name.begin(), name.end()), std::wstring(value.begin(), value.end()));
		};
		if (std::erase_if(a_defines, [](const auto& a_define) { return a_define.first == kImageSpaceFeatures; }))
			addAll(a_imageSpace);
		addAll(a_common);
		if (target.starts_with(L"cs_"))
			add(L"COMPUTESHADER", L"");
		else if (target.starts_with(L"vs_"))
			add(L"VSHADER", L"");
		else if (target.starts_with(L"ps_"))
			add(L"PSHADER", L"");
		return a_defines;
	}
}
