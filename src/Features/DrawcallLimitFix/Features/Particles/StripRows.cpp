// Five rows per point of the system's strips, as the snapshots hold them, in the system's space, so every render draws the same rows.

#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/QuadPattern.h"

namespace DCLF::Features::Particles
{
	namespace
	{
		// Two ribbons' quads for each point. The vertex stage folds those past a strip's end to a point.
		static_assert(ParticleSnapshots::kMaxStripPoints * 2 <= Extensions::kIndexedQuads);
		bool StripGeometrySource(Api::PaletteGeometrySource& a_source)
		{
			return Extensions::QuadPatternSource(a_source.units * 2, a_source);
		}

		void SampleStripChunk(const Api::PaletteRowsChunk& a_chunk)
		{
			for (auto& write : a_chunk.writes)
				ParticleSnapshots::CopyStrips(write);
		}
	}

	void RegisterStripRows(Api::InstallContext& a_context)
	{
		a_context.RegisterPaletteRows({ .name = "particle-strips",
			.itemClass = Api::FrameValueItemClass::ParticleStrips,
			.rule = ParticleSnapshots::kStripBlockRule,
			.geometrySource = &StripGeometrySource,
			.beginRun = &BeginSnapshotRun<ParticleSnapshots::stripSnapshots>,
			.sampleChunk = &SampleStripChunk,
			.endRun = &EndSnapshotRun<ParticleSnapshots::stripSnapshots> });
	}
}
