// The strip particle systems' palette rows class: five rows per point of the system's strips, as the snapshots hold them. The strips lie in
// the system's space whatever the camera, so every render draws the same rows.

#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/QuadPattern.h"
#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>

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

		void BeginStripRun(const Api::PaletteRowsRun& a_run)
		{
			auto& snapshots = ParticleSnapshots::Strips();
			for (auto& item : a_run.items)
				item.state = snapshots.Follow(item.geometry);
		}

		void SampleStripChunk(const Api::PaletteRowsChunk& a_chunk)
		{
			auto& snapshots = ParticleSnapshots::Strips();
			for (auto& write : a_chunk.writes) {
				ParticleSnapshots::Expanded expanded;
				snapshots.CopyStrips(*static_cast<ParticleSnapshots::Record*>(write.state), write.rows / ParticleSnapshots::kRowsPerStripPoint, write.palette, expanded);
				if (!expanded.snapshot)
					continue;
				std::memcpy(write.world, expanded.world, sizeof(write.world));
				std::memcpy(write.bound, expanded.bound, sizeof(write.bound));
				write.placed = true;
			}
		}

		void EndStripRun(const Api::PaletteRowsRun&)
		{
			ParticleSnapshots::Strips().EndRun();
		}
	}

	void RegisterStripRows(Api::InstallContext& a_context)
	{
		a_context.RegisterPaletteRows({ .name = "particle-strips",
			.itemClass = Api::FrameValueItemClass::ParticleStrips,
			.rule = ParticleSnapshots::kStripBlockRule,
			.geometrySource = &StripGeometrySource,
			.beginRun = &BeginStripRun,
			.sampleChunk = &SampleStripChunk,
			.endRun = &EndStripRun });
	}
}
