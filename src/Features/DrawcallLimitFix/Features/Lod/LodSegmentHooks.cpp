// Hooks the engine's LOD segment writers. After each write the shape is queued for the coordinator and its mirror update is pushed.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/ChangeOrder.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegmentEvents.h"
#include "RenderGraph/Async/EventQueue.h"

namespace DCLF::Features::Lod
{
	namespace
	{
		// No wake. Writes happen constantly as the camera moves and mostly leave the ranges unchanged, so the next pass takes them.
		RenderGraph::Frame::EventQueue<const void*> segmentEvents;

		void OnSegmentWrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* shape = SceneWriter::Arg<RE::BSGeometry*>(a_event, 0);
			ChangeOrder::Push([&] { Extensions::PushRangesUpdate(shape); }, [&] { segmentEvents.Push(shape); });
		}
	}

	void InstallSegmentHooks()
	{
		for (const std::uint32_t hook : { SWF_HOOK_LOD_SEGMENT_SHOW, SWF_HOOK_LOD_SEGMENT_HIDE, SWF_HOOK_LOD_SEGMENT_SHOW_ALL })
			SceneWriter::FollowCall(hook, &OnSegmentWrite, SWF_PHASE_POST);
	}

	std::size_t DrainSegmentEvents(Api::KeySink& a_sink)
	{
		return segmentEvents.Drain(a_sink);
	}
}
