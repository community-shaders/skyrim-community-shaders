// The coordinator's singleton and its per-geometry lookups.

#include "Internal.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

namespace SceneRenderer::Scene
{
	Coordinator& Coordinator::Get()
	{
		// Never destroyed: the scene lanes may have ended in the middle of a job at the process's end, and nothing may release engine objects there.
		static auto& store = *new Coordinator;
		return store;
	}

	std::uint32_t Coordinator::SceneStep() const
	{
		return sceneWorkThread ? sceneFrame : FrameView::Get().SceneStep();
	}

	std::int32_t Coordinator::FindObject(const RE::BSGeometry* a_geometry) const
	{
		const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
		return it == tracked.end() || it->second.slot == kNoObjectSlot ? -1 : static_cast<std::int32_t>(it->second.slot);
	}

	const char* Coordinator::NameOf(const void* a_key) const
	{
		const auto* record = mirror.Node(a_key);
		return record && !record->name.empty() ? record->name.c_str() : "?";
	}
}
