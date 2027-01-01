#include "Features/DrawcallLimitFix/Features/Lod/LodSegmentHooks.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodSegments.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/EngineEvents.h"

namespace DCLF::Features::Lod
{
	namespace
	{
		/** @brief Whether the segment draws. Showing the whole shape draws segment 0 by its run alone and leaves it disabled. */
		bool SegmentDrawn(const SWF_EventHeader* a_event)
		{
			const auto index = SceneWriter::Arg<std::uint32_t>(a_event, 1);
			const auto& segment = Engine::At<const LodSegments::Segment*>(SceneWriter::Arg<const void*>(a_event, 0), LodSegments::kSegments)[index];
			return segment.enabled || (index == 0 && segment.runStart && SceneWriter::IsPre(a_event));
		}

		// The terrain manager writes every segment around the player again every 64 game updates, thousands of them, and nearly all keep their value.
		void OnSegmentWrite(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (SceneWriter::IsPre(a_event))
				a_scratch[0] = SegmentDrawn(a_event);
			else if (SegmentDrawn(a_event) != (a_scratch[0] != 0))
				Extensions::PushRangesUpdate(SceneWriter::Arg<RE::BSGeometry*>(a_event, 0));
		}

		void OnShowAll(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			Extensions::PushRangesUpdate(SceneWriter::Arg<RE::BSGeometry*>(a_event, 0));
		}

		/**
		 * @brief BGSTerrainChunk::Prepare (SE 30947, AE 31750), before the chunk's first attach. It gives the land mesh a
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
		SceneWriter::FollowCall(SWF_HOOK_LOD_SEGMENT_SHOW, &OnSegmentWrite);
		SceneWriter::FollowCall(SWF_HOOK_LOD_SEGMENT_HIDE, &OnSegmentWrite);
		SceneWriter::FollowCall(SWF_HOOK_LOD_SEGMENT_SHOW_ALL, &OnShowAll, SWF_PHASE_POST);
		stl::detour_thunk<TerrainChunkPrepare>(REL::RelocationID(30947, 31750));
		if (!TerrainChunkPrepare::func.address())
			::RenderGraph::Fatal("Drawcall Limit Fix", "BGSTerrainChunk::Prepare could not be hooked, so terrain LOD would draw without its noise texture");
	}
}
