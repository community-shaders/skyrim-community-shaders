// Hooks the engine's LOD writers. After a segment write the shape is queued for the coordinator and its mirror update is pushed. After a
// terrain chunk gets its noise texture, its material is captured.

#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegmentEvents.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Fatal.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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

		/**
		 * @brief BGSTerrainChunk::Prepare (SE 0x1404ae090, AE 0x140509cd0), before the chunk's first attach. It gives the land mesh a
		 * material of its own and then stores the terrain noise texture into it with no setter, so the capture its SetMaterial made
		 * still names the default normal map.
		 */
		struct TerrainChunkPrepare
		{
			static void thunk(RE::BGSTerrainChunk* a_chunk)
			{
				const bool prepared = a_chunk->prepared;
				func(a_chunk);
				if (prepared || !a_chunk->landMesh)
					return;
				const auto* property = a_chunk->landMesh->GetGeometryRuntimeData().shaderProperty.get();
				if (property && property->material)
					Api::NoteMaterialWritten(property->material);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallWriteHooks()
	{
		for (const std::uint32_t hook : { SWF_HOOK_LOD_SEGMENT_SHOW, SWF_HOOK_LOD_SEGMENT_HIDE, SWF_HOOK_LOD_SEGMENT_SHOW_ALL })
			SceneWriter::FollowCall(hook, &OnSegmentWrite, SWF_PHASE_POST);
		stl::detour_thunk<TerrainChunkPrepare>(REL::RelocationID(30947, 31750));
		if (!TerrainChunkPrepare::func.address())
			::RenderGraph::Fatal("Drawcall Limit Fix", "BGSTerrainChunk::Prepare could not be hooked, so terrain LOD would draw without its noise texture");
	}

	std::size_t DrainSegmentEvents(Api::KeySink& a_sink)
	{
		return segmentEvents.Drain(a_sink);
	}
}
