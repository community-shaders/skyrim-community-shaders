// The portal graphs' always-render lists from their writers' events. See AlwaysRender.h.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AlwaysRender.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "RenderGraph/Fatal.h"

#include <ankerl/unordered_dense.h>

#include <shared_mutex>

namespace DCLF::AlwaysRender
{
	namespace
	{
		// Each listed object, with the number of graphs listing it. Keys only.
		std::shared_mutex g_lock;
		ankerl::unordered_dense::map<const void*, std::uint32_t> g_listed;

		/** @brief SWF_EVENT_ALWAYS_RENDER, on the writer's thread after its write. The object is alive: the list or SWF holds it. */
		void OnAlwaysRender(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_AlwaysRenderEvent*>(a_event);
			const auto* object = static_cast<const RE::NiAVObject*>(event.object);  // lifetime-ok: the event's object, held through the callback
			if (!object)
				return;
			const bool added = event.change == SWF_ALWAYS_RENDER_ADDED;
			// Only the first graph's entry and the last graph's exit change what the object is.
			bool changed = false;
			{
				const std::unique_lock lock(g_lock);
				if (added) {
					changed = g_listed[object]++ == 0;
				} else if (const auto it = g_listed.find(object); it != g_listed.end() && --it->second == 0) {
					g_listed.erase(it);
					changed = true;
				}
			}
			if (changed)
				ScenePublish::NoteAlwaysRender(*object, added);
		}
	}

	void Install()
	{
		static bool installed = false;
		if (installed)
			return;
		installed = true;
		// PostPostLoad required SWF_CAP_ALWAYS_RENDER before any hook was written.
		if (!SceneWriter::Subscribe(SWF_EVENT_ALWAYS_RENDER, &OnAlwaysRender))
			::RenderGraph::Fatal("Drawcall Limit Fix", "the scene writer framework refused the always-render list events after reporting them installed");
		logger::info("[DCLF] always-render lists followed from SceneWriterFramework's portal graph writers");
	}

	bool Listed(const void* a_object)
	{
		if (!a_object)
			return false;
		const std::shared_lock lock(g_lock);
		return g_listed.contains(a_object);
	}
}
