#include "Compat/SimpleDualSheath.h"

#include "Compat/Compat.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "EnginePorts/MainTick.h"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace Compat::SimpleDualSheath
{
	namespace
	{
		constexpr std::uint32_t kHidden = static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden);

		// The children attached hidden, held until an idle tick finds their live bit changed or kTicksHeld ticks pass. The mod's show can
		// come a few updates after the attach: the engine attaches the weapon to the mod's node through the mod's hook, and the mod's task
		// shows it later. SWF's hidden events are not used: their key is the store's base register, which need not be a scene object.
		// Attach events come from any writer thread.
		constexpr std::uint32_t kTicksHeld = 300;
		struct Reported
		{
			RE::NiPointer<RE::NiAVObject> object;
			bool hidden = false;
			std::uint32_t ticks = 0;
		};
		std::mutex g_lock;
		std::unordered_map<const RE::NiAVObject*, Reported> g_reported;
		std::uint64_t g_shows = 0;

		void Note(RE::NiAVObject* a_object, bool a_hidden)
		{
			const std::scoped_lock lock(g_lock);
			auto& entry = g_reported[a_object];
			if (!entry.object)
				entry.object.reset(a_object);
			entry.hidden = a_hidden;
			entry.ticks = 0;
		}

		// The mod attaches a weapon to its other node while it is still hidden, and shows it right after.
		void OnChildAttached(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ChildEvent*>(a_event);
			auto* child = static_cast<RE::NiAVObject*>(event.child);
			if (child && !event.unchanged && (child->GetFlags().underlying() & kHidden))
				Note(child, true);
		}

		// Main thread, with no frame job beside it, so the mod's tasks from this update have run. A child shown since its attach was
		// shown with no engine store.
		void ReportFlips()
		{
			std::vector<Reported> flipped;
			{
				const std::scoped_lock lock(g_lock);
				for (auto it = g_reported.begin(); it != g_reported.end();) {
					auto& entry = it->second;
					const bool hidden = (entry.object->GetFlags().underlying() & kHidden) != 0;
					if (hidden != entry.hidden) {
						flipped.push_back({ std::move(entry.object), hidden });
						it = g_reported.erase(it);
					} else if (++entry.ticks >= kTicksHeld) {
						it = g_reported.erase(it);
					} else {
						++it;
					}
				}
			}
			const auto* api = SceneRenderer::SceneWriter::Api();
			for (const auto& entry : flipped) {
				// The mod already stored the bit, so Write would see no change and fire nothing. NotifyWritten reports the store.
				api->NotifyWritten(entry.object.get(), SWF_FIELD_HIDDEN);
				if (++g_shows <= 5)
					logger::info("[Compat] Simple Dual Sheath: '{}' was {} with no engine store; reported to SceneWriterFramework", entry.object->name.c_str(),
						entry.hidden ? "hidden" : "shown");
			}
		}
	}

	void Install()
	{
		if (!IsLoaded(Mod::SimpleDualSheath))
			return;
		const auto* api = SceneRenderer::SceneWriter::Api();
		if (!api || api->abiMinor < 2 || !SceneRenderer::SceneWriter::Has(SWF_CAP_STRUCTURE)) {
			logger::warn("[Compat] Simple Dual Sheath: SceneWriterFramework has no attach events or no writes; its sheathed left-hand weapons stay hidden in the render graph modes");
			return;
		}
		if (!SceneRenderer::SceneWriter::Subscribe(SWF_EVENT_CHILD_ATTACHED, &OnChildAttached))
			return;
		if (!::RenderGraph::Engine::MainTick::AddIdle("Simple Dual Sheath's hidden flips", &ReportFlips))
			return;
		logger::info("[Compat] Simple Dual Sheath: children attached hidden and shown by the mod are reported to SceneWriterFramework");
	}
}
