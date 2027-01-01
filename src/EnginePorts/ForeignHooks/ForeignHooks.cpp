#include "EnginePorts/ForeignHooks/ForeignHooks.h"

#include "Diagnostics/Capture/Helpers.h"
#include "EnginePorts/CodeCheck.h"
#include "RenderGraph/Native/ChainedCalls.h"
#include "Snapshot/Publication.h"
#include "Utils/HookOriginals.h"
#include "Utils/Modules.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <tuple>
#include <utility>

namespace RenderGraph::Engine::ForeignHooks
{
	namespace
	{
		using NeverRun::Area;

		/** @brief Hooks in never-run code whose work CS does for the plugin. */
		struct Handled
		{
			const char* module;
			const char* function;
		};
		constexpr Handled kHandled[] = {
			// CS binds the land textures it keeps (TerrainHelperIntegration.cpp).
			{ "TerrainHelper.dll", "BSLightingShader::SetupMaterial" },
			// Its bBSLightingShaderForceAlphaTest. CS tests alpha for every surface whose alpha property asks for it (LightingDescriptors.cpp).
			{ "EngineFixes.dll", "BSBatchRenderer::RenderPassImmediately" },
			// Its bBSLightingShaderPropertyShadowMap repairs the engine's list of shadow map passes. CS draws the shadow maps without that list.
			{ "EngineFixes.dll", "BSShadowLight::AccumulateShadowMap" },
			// Its test for a small world, so that the local map draws water there too (MenuScenesLocalMap.cpp).
			{ "LocalMapUpgrade.dll", "LocalMapRenderer::Render" },
		};

		/** @brief Main::RenderPlayerView's calls that plugins hook to change what they call, so the report names that function. */
		struct NamedCall
		{
			Native::ChainedCalls::Call call;
			REL::RelocationID function;
		};
		const NamedCall kNamedCalls[] = {
			{ { 0x335, 0x335, 0x353, "VolumetricLightingDescriptor::Render" }, REL::RelocationID(100306, 107023) },
		};

		struct ReplacedCall
		{
			std::uintptr_t site;
			const NeverRun::Function* function;
		};

		std::vector<ReplacedCall> g_replacedCalls;
		std::vector<Source> g_sources;
		KnownStub g_knownStub = nullptr;
		std::vector<Plugin> g_early;  // what KeepHooks found
		std::atomic<bool> g_dataLoaded{ false };
		std::atomic<const Report*> g_latest{ nullptr };

		const NeverRun::Function* Find(REL::RelocationID a_function)
		{
			const auto functions = NeverRun::Functions();
			const auto function = std::ranges::find(functions, a_function.id(), &NeverRun::Function::Id);
			return function != functions.end() ? &*function : nullptr;
		}

		/** @brief Where a function's code ends: past the pieces that follow its first one. */
		std::uintptr_t FunctionEnd(std::uintptr_t a_begin)
		{
			auto end = a_begin;
			for (;;) {
				DWORD64 base = 0;
				const auto* piece = ::RtlLookupFunctionEntry(end, &base, nullptr);
				if (!piece || Util::CodeAddress::FunctionStart(reinterpret_cast<const void*>(end)) != reinterpret_cast<const void*>(a_begin))
					return end;
				end = base + piece->EndAddress;
			}
		}

		class Collector final : public Scan
		{
		public:
			/** @brief a_known holds what an earlier look found. Such a hook stays dead when another plugin's hides it now. */
			Collector(bool a_worldLoaded, std::vector<Plugin> a_known) :
				plugins(std::move(a_known)), worldLoaded(a_worldLoaded) {}

			/** @brief What a_target leads to, when another plugin put it there. */
			void Take(std::uintptr_t a_target, Area a_area, std::string a_function, std::string a_where, std::string a_callers = {})
			{
				const auto to = CodeCheck::FollowJumps(a_target);
				if (CodeCheck::IsGameCode(to) || CodeCheck::IsOwnCode(to) || !CodeCheck::IsExecutable(to))
					return;
				const auto module = CodeCheck::ModuleAt(to);
				if (!module) {
					if (g_knownStub && g_knownStub(a_target))
						return;
					unowned.push_back(fmt::format("{} ({})", a_function, a_where));
					return;
				}
				const auto name = ::Util::ModuleFileName(module);
				if (std::ranges::any_of(kHandled, [&](const Handled& a_handled) { return _stricmp(a_handled.module, name.c_str()) == 0 && a_function == a_handled.function; }))
					return;
				auto plugin = std::ranges::find(plugins, name, &Plugin::module);
				if (plugin == plugins.end())
					plugin = plugins.insert(plugin, Plugin{ .module = name });
				Hook hook{ a_area, std::move(a_function), std::move(a_where), std::move(a_callers), ::Util::ModuleOffset(to) };
				const auto same = [&](const Hook& a_other) { return a_other.function == hook.function && a_other.where == hook.where && a_other.target == hook.target; };
				if (std::ranges::none_of(plugin->hooks, same))
					plugin->hooks.push_back(std::move(hook));
			}

			void Slot(const std::uintptr_t* a_slot, Area a_area, std::string a_function, std::string a_where) override
			{
				Originals(reinterpret_cast<std::uintptr_t>(a_slot), [&](std::uintptr_t a_original) { TakeSlot(a_original, a_area, a_function, a_where); });
				TakeSlot(*a_slot, a_area, a_function, a_where);
			}

			void Function(const NeverRun::Function& a_function)
			{
				const auto id = a_function.Id();
				if (!id)
					return;
				const auto begin = REL::ID(id).address();
				const auto end = (std::max)(FunctionEnd(begin), begin + 1);
				const auto where = [&](std::uintptr_t a_at) { return a_at == begin ? fmt::format("id {}", id) : fmt::format("id {}+0x{:X}", id, a_at - begin); };
				const auto take = [&](std::uintptr_t a_target, std::uintptr_t a_at) {
					const auto named = std::ranges::find(kNamedCalls, a_at, [](const NamedCall& a_call) { return a_call.call.Site(); });
					if (const auto* called = named != std::end(kNamedCalls) ? Find(named->function) : nullptr)
						Take(a_target, called->area, called->name, fmt::format("id {}, its call at {}", called->Id(), where(a_at)), called->callers);
					else
						Take(a_target, a_function.area, a_function.name, where(a_at), a_function.callers);
				};
				for (const auto& entry : ::Util::HookOriginals::All())
					if (entry.site >= begin && entry.site < end)
						take(entry.site == begin ? EntryHook(entry.original) : entry.original, entry.site);
				if (a_function.entry == NeverRun::Entry::NeverRuns || (a_function.entry == NeverRun::Entry::PutBack && worldLoaded))
					take(EntryHook(begin), begin);
				for (auto branch = CodeCheck::NextBranchOut(begin, end); branch.site; branch = CodeCheck::NextBranchOut(branch.next, end))
					if (branch.site != begin && std::ranges::find(chained, branch.site) == chained.end())
						take(*reinterpret_cast<const std::uint8_t*>(branch.site) == 0xE8 ? ::Util::VersionedRelocation::GetCallTarget(branch.site) : branch.target, branch.site);
			}

			void ReplacedCalls()
			{
				for (const auto& call : g_replacedCalls)
					Originals(call.site, [&](std::uintptr_t a_original) {
						Take(a_original, call.function->area, call.function->name, fmt::format("id {}, a call of it", call.function->Id()), call.function->callers);
					});
			}

			std::vector<Plugin> plugins;
			std::vector<std::string> unowned;

		private:
			/** @brief A slot holds the hook itself, or a function whose entry is patched. The table of functions has the second one. */
			void TakeSlot(std::uintptr_t a_target, Area a_area, const std::string& a_function, const std::string& a_where)
			{
				if (!CodeCheck::InGameCode(a_target))
					Take(a_target, a_area, a_function, a_where);
			}

			/** @brief a_entry when it starts with a jump, else 0, which nothing takes. A detour's trampoline starts with the entry's old code. */
			static std::uintptr_t EntryHook(std::uintptr_t a_entry) { return a_entry && CodeCheck::FollowJumps(a_entry) != a_entry ? a_entry : 0; }

			template <class F>
			static void Originals(std::uintptr_t a_site, F&& a_take)
			{
				for (const auto& entry : ::Util::HookOriginals::All())
					if (entry.site == a_site)
						a_take(entry.original);
			}

			const bool worldLoaded;
			const std::array<std::uintptr_t, 10> chained = Native::ChainedCalls::Sites();
		};

		/** @brief One line for each plugin and area, without those a_before had. */
		void Log(const Report& a_report, const Report* a_before)
		{
			for (const auto& plugin : a_report.plugins) {
				if (a_before && std::ranges::find(a_before->plugins, plugin) != a_before->plugins.end())
					continue;
				for (const auto area : plugin.areas) {
					std::string list;
					std::string last;
					for (const auto& hook : plugin.hooks) {
						if (hook.area != area)
							continue;
						if (hook.function == last)
							list += fmt::format("; {}", hook.where);
						else
							list += fmt::format("{}{} ({}", list.empty() ? "" : "), ", hook.function, hook.where);
						last = hook.function;
					}
					logger::warn("[Compat] {} changes {}: it hooks {}). The native renderer never runs that code, so these hooks do nothing, and this part of the mod may be missing",
						plugin.module, NeverRun::AreaText(area, &NeverRun::English), list);
				}
			}
			if (!a_report.unowned.empty() && (!a_before || a_before->unowned != a_report.unowned)) {
				std::string list;
				for (const auto& hook : a_report.unowned)
					list += fmt::format("{}{}", list.empty() ? "" : ", ", hook);
				logger::info("[Compat] {} hooks in code the native renderer never runs lead to code made at run time, so their plugin is unknown: {}", a_report.unowned.size(), list);
			}
		}

		void Look(Collector& a_collector)
		{
			for (const auto& function : NeverRun::Functions())
				a_collector.Function(function);
			for (const auto& slot : NeverRun::Slots()) {
				const auto functions = NeverRun::Functions();
				const auto function = std::ranges::find(functions, std::string_view(slot.name), [](const NeverRun::Function& a_function) { return std::string_view(a_function.name); });
				auto where = fmt::format("vtable slot {}", slot.slot);
				if (function != functions.end() && function->Id())
					where = fmt::format("id {}, {}", function->Id(), where);
				a_collector.Slot(reinterpret_cast<const std::uintptr_t*>(slot.table.address()) + slot.slot, slot.area, slot.name, std::move(where));
			}
			a_collector.ReplacedCalls();
			for (const auto source : g_sources)
				source(a_collector);
		}

		void Check(bool a_worldLoaded)
		{
			const auto begin = std::chrono::steady_clock::now();
			const auto* before = Latest();
			Collector collector(a_worldLoaded, before ? before->plugins : g_early);
			Look(collector);

			auto report = std::make_unique<Report>();
			report->worldLoaded = a_worldLoaded;
			report->unowned = std::move(collector.unowned);
			report->plugins = std::move(collector.plugins);
			std::ranges::sort(report->plugins, {}, &Plugin::module);
			for (auto& plugin : report->plugins) {
				plugin.areas.clear();
				std::ranges::stable_sort(plugin.hooks, {}, [](const Hook& a_hook) { return std::tie(a_hook.area, a_hook.function); });
				for (const auto& hook : plugin.hooks)
					if (plugin.areas.empty() || plugin.areas.back() != hook.area)
						plugin.areas.push_back(hook.area);
			}
			Log(*report, before);
			const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - begin;
			logger::info("[Compat] looked for other plugins' hooks in {} functions and {} virtual functions the native renderer never runs: {} plugins have some ({:.1f} ms)",
				NeverRun::Functions().size(), NeverRun::Slots().size(), report->plugins.size(), took.count());
			if (::Util::HookOriginals::Overflowed())
				logger::warn("[Compat] CS has more hooks than HookOriginals::kMost, so hooks hidden by the last ones were not looked at");
			g_latest.store(report.release(), std::memory_order_release);  // there are at most two
		}

		void AtCapture(Snapshot::Builder& a_builder)
		{
			if (a_builder.Built().worldLoaded)
				CheckLoadedWorld();
			else if (!Latest() && g_dataLoaded.load(std::memory_order_acquire))
				Check(false);
		}

		std::string Json()
		{
			const auto* report = Latest();
			if (!report)
				return "{}";
			json plugins = json::array();
			for (const auto& plugin : report->plugins) {
				json hooks = json::array();
				for (const auto& hook : plugin.hooks)
					hooks.push_back({ { "area", NeverRun::AreaText(hook.area, &NeverRun::English) }, { "function", hook.function }, { "where", hook.where }, { "neverRunCallers", hook.callers },
						{ "target", hook.target } });
				plugins.push_back({ { "plugin", plugin.module }, { "hooks", std::move(hooks) } });
			}
			return Diagnostics::Capture::JsonText({ { "worldLoaded", report->worldLoaded }, { "plugins", std::move(plugins) }, { "unknownPlugin", report->unowned } });
		}
	}

	void Install()
	{
		namespace Capture = Diagnostics::Capture;
		Snapshot::RegisterCapture(&AtCapture);
		Capture::RegisterSnapshot("plugin-hooks.json", Capture::Thread::Worker, Capture::Moment::End, [](std::string_view) { return Json(); });
	}

	void KeepHooks()
	{
		Collector collector(false, std::move(g_early));
		Look(collector);
		g_early = std::move(collector.plugins);
	}

	void OnDataLoaded()
	{
		KeepHooks();
		g_dataLoaded.store(true, std::memory_order_release);
	}

	void CheckLoadedWorld()
	{
		if (const auto* latest = Latest(); !latest || !latest->worldLoaded)
			Check(true);
	}

	void NoteReplacedCall(std::uintptr_t a_site, REL::RelocationID a_function)
	{
		if (const auto* function = Find(a_function))
			g_replacedCalls.push_back({ a_site, function });
	}

	void AddSource(Source a_source)
	{
		g_sources.push_back(a_source);
	}

	void SetKnownStub(KnownStub a_knownStub)
	{
		g_knownStub = a_knownStub;
	}

	const Report* Latest()
	{
		return g_latest.load(std::memory_order_acquire);
	}
}
