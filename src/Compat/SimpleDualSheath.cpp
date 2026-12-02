#include "Compat/SimpleDualSheath.h"

#include "Compat/Compat.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "RenderGraph/Engine/MainTick.h"

#include <mutex>
#include <unordered_map>

namespace Compat::SimpleDualSheath
{
	namespace
	{
		constexpr std::uint32_t kHidden = static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden);

		// The children attached hidden in this update, held until the next idle tick compares them with the live bit. SWF's hidden
		// events are not used: their key is the store's base register, which need not be a scene object. Attach events come from any
		// writer thread.
		struct Reported
		{
			RE::NiPointer<RE::NiAVObject> object;
			bool hidden = false;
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
		}

		// The mod attaches a weapon to its other node while it is still hidden, and shows it right after.
		void OnChildAttached(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ChildEvent*>(a_event);
			auto* child = static_cast<RE::NiAVObject*>(event.child);
			if (child && !event.unchanged && (child->GetFlags().underlying() & kHidden))
				Note(child, true);
		}

		// Main thread, with no frame job beside it, so the mod's task from this update has run. A child shown since its attach was
		// shown with no engine store.
		void ReportFlips()
		{
			std::unordered_map<const RE::NiAVObject*, Reported> reported;
			{
				const std::scoped_lock lock(g_lock);
				reported.swap(g_reported);
			}
			const auto* api = DCLF::SceneWriter::Api();
			for (const auto& [key, entry] : reported) {
				const bool hidden = (entry.object->GetFlags().underlying() & kHidden) != 0;
				if (hidden == entry.hidden)
					continue;
				// Stores the bit it already holds and fires the scene write event DCLF's mirror takes.
				api->Write(SWF_WRITE_HIDDEN, entry.object.get(), hidden ? 1 : 0);
				if (++g_shows <= 5)
					logger::info("[Compat] Simple Dual Sheath: '{}' was {} with no engine store; reported to SceneWriterFramework", entry.object->name.c_str(),
						hidden ? "hidden" : "shown");
			}
		}
	}

	void Install()
	{
		if (!IsLoaded(Mod::SimpleDualSheath))
			return;
		const auto* api = DCLF::SceneWriter::Api();
		if (!api || api->abiMinor < 2 || !DCLF::SceneWriter::Has(SWF_CAP_STRUCTURE)) {
			logger::warn("[Compat] Simple Dual Sheath: SceneWriterFramework has no attach events or no writes; its sheathed left-hand weapons stay hidden in the render graph modes");
			return;
		}
		if (!DCLF::SceneWriter::Subscribe(SWF_EVENT_CHILD_ATTACHED, &OnChildAttached))
			return;
		if (!::RenderGraph::Engine::MainTick::AddIdle("Simple Dual Sheath's hidden flips", &ReportFlips))
			return;
		logger::info("[Compat] Simple Dual Sheath: children attached hidden and shown by the mod are reported to SceneWriterFramework");
	}
}
