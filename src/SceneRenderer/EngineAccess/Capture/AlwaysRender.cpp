// The portal graphs' always-render lists from their writers' events. See AlwaysRender.h.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AlwaysRender.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/KeyCounts.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "RenderGraph/Fatal.h"

namespace DCLF::AlwaysRender
{
	namespace
	{
		// Each listed object, with the number of graphs listing it. Keys only. The engine changes these lists on any thread.
		KeyCounts<> g_listed;

		/** @brief SWF_EVENT_ALWAYS_RENDER, on the writer's thread after its write. The object is alive: the list or SWF holds it. */
		void OnAlwaysRender(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_AlwaysRenderEvent*>(a_event);
			const auto* object = static_cast<const RE::NiAVObject*>(event.object);  // lifetime-ok: the event's object, held through the callback
			if (!object)
				return;
			const bool added = event.change == SWF_ALWAYS_RENDER_ADDED;
			// Only the first graph's entry and the last graph's exit change what the object is.
			const bool changed = added ? g_listed.Add(object) : g_listed.Remove(object);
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
		SceneWriter::Follow(SWF_EVENT_ALWAYS_RENDER, &OnAlwaysRender);
		logger::info("[DCLF] always-render lists followed from SceneWriterFramework's portal graph writers");
	}

	bool Listed(const void* a_object)
	{
		return a_object && g_listed.Has(a_object);
	}

	void Update()
	{
		g_listed.Fold(32);
	}
}
