#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"

#include <swf/swf.hpp>
#include <swf/swf_embed.h>

namespace DCLF::SceneWriter
{
	namespace
	{
		std::atomic<const SWF_Api*> api{ nullptr };
		// The oldest provider DCLF runs on: SWF_EVENT_CHILD_DETACHED.
		constexpr std::uint32_t kMinAbiMinor = 14;
		// When the next connect may run, in steady-clock ticks.
		std::atomic<std::int64_t> nextConnect{ 0 };

		void LogSink(std::int32_t a_level, const char* a_message)
		{
			switch (a_level) {
			case SWF_LOG_DEBUG:
				logger::debug("[SWF] {}", a_message);
				break;
			case SWF_LOG_WARN:
				logger::warn("[SWF] {}", a_message);
				break;
			case SWF_LOG_ERROR:
				logger::error("[SWF] {}", a_message);
				break;
			default:
				logger::info("[SWF] {}", a_message);
				break;
			}
		}

		std::vector<IntegrityChange> integrityChanges;
		bool integrityChecked = false;

		// The families in a_caps by SWF's names.
		std::string CapNames(SWF_Caps a_caps)
		{
			static constexpr std::pair<SWF_Caps, const char*> kNames[] = { { SWF_CAP_HIDDEN, "hidden" }, { SWF_CAP_SWITCH_INDEX, "switch-index" },
				{ SWF_CAP_FADE_RESET, "fade-reset" }, { SWF_CAP_STRUCTURE, "structure" }, { SWF_CAP_SWITCH_STRUCTURAL, "switch-structural" },
				{ SWF_CAP_MOVES, "moves" }, { SWF_CAP_FADE_CALLS, "fade-calls" }, { SWF_CAP_NODE_CALLS, "node-calls" },
				{ SWF_CAP_PROPERTY_CALLS, "property-calls" }, { SWF_CAP_GEOMETRY_CALLS, "geometry-calls" }, { SWF_CAP_MATERIAL_CALLS, "material-calls" },
				{ SWF_CAP_ACTOR_CALLS, "actor-calls" }, { SWF_CAP_DECAL_CALLS, "decal-calls" }, { SWF_CAP_LOD_SEGMENT_CALLS, "lod-segment-calls" },
				{ SWF_CAP_TREE_LOD_CALLS, "tree-lod-calls" }, { SWF_CAP_TREE_ANIM_CALLS, "tree-anim-calls" }, { SWF_CAP_EFFECT_CALLS, "effect-calls" },
				{ SWF_CAP_CELL_PLACEMENT_CALLS, "cell-placement-calls" }, { SWF_CAP_ALWAYS_RENDER, "always-render" }, { SWF_CAP_LOADED_3D, "loaded-3d" } };
			std::string names;
			for (const auto& [cap, name] : kNames)
				if (a_caps & cap)
					names += (names.empty() ? "" : ", ") + std::string(name);
			return names;
		}
	}

	void Elect()
	{
		SWF_Embed_SetLogSink(&LogSink);
		// The embedded copy's answer is null for a provider older than this build, which another plugin may host.
		const auto* provider = SWF_Embed_OnPostLoad();
		api.store(provider ? provider : SWF_Connect(kMinAbiMinor), std::memory_order_release);
	}

	const SWF_Api* Api()
	{
		if (const auto* provider = api.load(std::memory_order_acquire))
			return provider;
		// Another host's election may have run without CS's. A connect walks the process's modules, and the scene writes call
		// this per object on job threads, so without a provider it is tried at most once a second.
		const std::int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
		std::int64_t next = nextConnect.load(std::memory_order_relaxed);
		const auto wait = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(1)).count();
		if (now < next || !nextConnect.compare_exchange_strong(next, now + wait, std::memory_order_relaxed))
			return nullptr;
		const auto* provider = SWF_Connect(kMinAbiMinor);
		if (provider)
			api.store(provider, std::memory_order_release);
		return provider;
	}

	SWF_Caps Caps()
	{
		const auto* provider = Api();
		return provider ? provider->GetCaps() : 0;
	}

	std::string MissingReason()
	{
		const auto* provider = Api();
		if (!provider) {
			if (const auto* older = SWF_Connect(0))
				return fmt::format("another plugin's SceneWriterFramework is too old: its interface is {0}.{1}, DCLF needs {0}.{2} or newer", SWF_ABI_MAJOR, older->abiMinor, kMinAbiMinor);
			return "no SceneWriterFramework provider (see the [SWF] log lines)";
		}
		const SWF_Caps missing = kRequiredCaps & ~provider->GetCaps();
		if (!missing)
			return {};
		const std::string names = CapNames(missing);
		SWF_ProviderInfo info{};
		info.size = sizeof(info);
		provider->GetProviderInfo(&info);
		return fmt::format("SceneWriterFramework ({} {}) could not install the hooks DCLF needs: {} (another plugin patched them first; see the [SWF] log lines)",
			info.hostName ? info.hostName : "?", swf::VersionString(info.implVersion), names);
	}

	namespace
	{
		thread_local std::uint32_t t_event = 0;
		HandlerTimer g_timer;

		/** @brief Calls the handler that a_user names with the event open on this thread, and timed when a timer is set. */
		void ObservedHandler(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void* a_user)
		{
			const auto handler = reinterpret_cast<SWF_EventFn>(a_user);
			const auto outer = std::exchange(t_event, a_event->id);
			if (g_timer.begin)
				g_timer.begin(*a_event);
			handler(a_event, a_scratch, nullptr);
			if (g_timer.end)
				g_timer.end(*a_event);
			t_event = outer;
		}

		bool observing = false;
	}

	void ObserveHandlers(HandlerTimer a_timer)
	{
		observing = true;
		if (a_timer.begin)
			g_timer = a_timer;
	}

	std::uint32_t CurrentEvent() { return t_event; }

	std::string EventName(std::uint32_t a_event)
	{
		static constexpr std::array<const char*, 13> kEvents{ "none", "written", "hidden", "switch index", "fade reset", "child attached", "child detaching",
			"switch structural", "moved", "scene write", "always render", "3d loaded", "child detached" };
		// By SWF_HOOK_* number.
		static constexpr std::array<const char*, SWF_HOOK_COUNT - 1> kHooks{
			"fade on visible", "fade update", "fade lod level", "fade set range", "fade set lod type", "cell place reference", "cell place reference at",
			"rigid body motion type", "release collision object", "set collision object", "prepend controller", "remove controller", "havok node transform",
			"dismember partition", "biped dismember partitions", "property set flags", "property set material", "lighting set material alpha",
			"lighting get render passes", "properties set flag", "properties set fade node", "properties projected uv", "set external emittance",
			"sky set color", "geometry attach alpha", "alphas set threshold", "weapon blood geometry", "land setup properties", "land blend params",
			"float controller update", "color controller update", "material copy members", "material load texture set", "material clear textures",
			"material receive values", "fade snap", "actor set alpha", "actor update 3d position", "actor sky cell skin", "actor ragdoll job",
			"decal array edit", "lod segment show", "lod segment hide", "lod segment show all", "tree lod refill", "instance add group",
			"instance remove group", "tree anim add", "tree anim remove", "tree anim clear", "effect float controller update",
			"effect color controller update", "effect material copy members", "havok init", "reference disable", "enable command", "flora harvest alphas",
			"water normals update", "reference enable", "set refraction", "alpha test ref controller update", "effect set material alpha", "effect data set",
			"animated cell objects", "particles job", "update cell node", "add light", "add bslight", "remove light", "object update",
			"process queued lights", "cell light colors", "effect get render passes", "cell place 3d", "portal graph commit", "portal graph add",
			"portal graph remove", "portal graph destroy", "water add", "water flowmap", "dismember show all"
		};
		if (a_event < kEvents.size())
			return kEvents[a_event];
		if (a_event > SWF_EVENT_CALL_BASE && a_event <= SWF_EVENT_CALL_BASE + kHooks.size())
			return kHooks[a_event - SWF_EVENT_CALL_BASE - 1];
		return fmt::format("event {}", a_event);
	}

	bool Subscribe(std::uint32_t a_event, SWF_EventFn a_fn, std::uint32_t a_phases, std::int32_t a_priority)
	{
		const auto* provider = Api();
		SWF_Subscription subscription = 0;
		const auto handler = observing ? &ObservedHandler : a_fn;
		void* user = observing ? reinterpret_cast<void*>(a_fn) : nullptr;
		const SWF_Result result = provider ? provider->Subscribe(a_event, a_phases, a_priority, handler, user, &subscription) : SWF_E_NOT_READY;
		if (result != SWF_OK)
			logger::warn("[DCLF] scene writer event {} not subscribed (SWF result {})", a_event, result);
		return result == SWF_OK;
	}

	void CheckIntegrity()
	{
		const auto* provider = Api();
		if (!provider || provider->abiMinor < 1)
			return;
		integrityChanges.clear();
		provider->CheckIntegrity(
			[](const SWF_IntegrityEntry* a_entry, void*) {
				integrityChanges.push_back({ a_entry->family ? a_entry->family : "?", a_entry->module ? a_entry->module : "", a_entry->kind, a_entry->offset });
			},
			nullptr);
		integrityChecked = true;
	}

	const std::vector<IntegrityChange>& IntegrityChanges() { return integrityChanges; }
	bool IntegrityChecked() { return integrityChecked; }

	std::string ProviderLine()
	{
		const auto* provider = Api();
		if (!provider)
			return "none (no copy of SceneWriterFramework elected; see the [SWF] log lines)";
		SWF_ProviderInfo info{};
		info.size = sizeof(info);
		provider->GetProviderInfo(&info);
		return fmt::format("{} {} (ABI {}.{}, {} candidate(s))", info.hostName ? info.hostName : "?", swf::VersionString(info.implVersion), info.abiMajor,
			info.abiMinor, info.candidateCount);
	}

	std::string CapsLine()
	{
		const std::string names = CapNames(Caps());
		return names.empty() ? "none" : names;
	}

	bool AddFilter(std::uint32_t a_filter, SWF_FilterFn a_fn, std::int32_t a_priority)
	{
		const auto* provider = Api();
		SWF_Subscription filter = 0;
		const SWF_Result result = provider ? provider->AddFilter(a_filter, a_priority, a_fn, nullptr, &filter) : SWF_E_NOT_READY;
		if (result != SWF_OK)
			logger::warn("[DCLF] scene writer filter {} not added (SWF result {})", a_filter, result);
		return result == SWF_OK;
	}
}
