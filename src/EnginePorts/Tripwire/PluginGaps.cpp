#include "EnginePorts/Tripwire/PluginGaps.h"

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"

#include <algorithm>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::Tripwire::PluginGaps
{
	namespace
	{
		struct GapSite
		{
			const void* caller;
			const char* method;
			const char* reason;
			std::size_t detail;
			bool operator==(const GapSite&) const = default;
		};
		struct GapSiteHash
		{
			std::size_t operator()(const GapSite& a_site) const noexcept
			{
				std::size_t hash = std::hash<const void*>{}(a_site.caller);
				for (const std::size_t part : { std::hash<const void*>{}(a_site.method), std::hash<const void*>{}(a_site.reason), a_site.detail })
					hash = hash * 1099511628211ull ^ part;
				return hash;
			}
		};

		/** @brief One kind of call one plugin did not get, from any of its call sites. */
		struct Gap
		{
			std::string what;
			std::uint64_t calls = 0;
		};

		struct GapTable
		{
			std::mutex lock;
			std::map<std::string, std::vector<Gap>, std::less<>> plugins;                         // by plugin, in the order first seen
			std::unordered_map<GapSite, std::pair<std::string, std::size_t>, GapSiteHash> sites;  // the plugin and its entry's index
			std::uint64_t calls = 0, reported = 0;
		};
		GapTable& GetGapTable()
		{
			static auto* table = new GapTable;  // never destroyed: plugins may call during shutdown
			return *table;
		}
	}

	void Note(const void* a_caller, const char* a_interface, const char* a_method, const char* a_reason, std::string_view a_detail)
	{
		a_caller = ForeignDraws::JudgedCaller(a_caller);
		if (IsOwnCode(a_caller) || IsGameCode(a_caller))
			return;
		auto& table = GetGapTable();
		const GapSite site{ a_caller, a_method, a_reason, std::hash<std::string_view>{}(a_detail) };
		{
			std::lock_guard guard(table.lock);
			if (const auto found = table.sites.find(site); found != table.sites.end()) {
				++table.calls;
				++table.plugins[found->second.first][found->second.second].calls;
				return;
			}
		}
		// Naming a module takes the loader's lock, so it is done outside this one.
		auto plugin = ModuleNameAt(a_caller);
		const auto where = DescribeCaller(a_caller);
		auto what = a_detail.empty() ? fmt::format("{}::{}: {}", a_interface, a_method, a_reason) :
		                               fmt::format("{}::{} {}: {}", a_interface, a_method, a_detail, a_reason);
		bool added = false;
		{
			std::lock_guard guard(table.lock);
			auto& gaps = table.plugins[plugin];
			auto entry = std::ranges::find(gaps, what, &Gap::what);
			if (entry == gaps.end()) {
				added = true;
				entry = gaps.insert(gaps.end(), Gap{ what });
			}
			++entry->calls;
			++table.calls;
			table.sites.try_emplace(site, plugin, static_cast<std::size_t>(entry - gaps.begin()));
		}
		if (added)
			logger::warn("[ORG] plugin calls: {} calls {} (from {}). Only this call is affected; the plugin's other drawing goes on", plugin, what, where);
	}

	void Report(std::string_view a_reason)
	{
		auto& table = GetGapTable();
		std::lock_guard guard(table.lock);
		if (table.calls == table.reported)
			return;
		table.reported = table.calls;
		for (const auto& [plugin, gaps] : table.plugins) {
			std::string text;
			for (const auto& gap : gaps)
				text += fmt::format("{}{} x{}", text.empty() ? "" : "; ", gap.what, gap.calls);
			logger::info("[ORG] plugin calls ({}): {}: {}", a_reason, plugin, text);
		}
	}
}
