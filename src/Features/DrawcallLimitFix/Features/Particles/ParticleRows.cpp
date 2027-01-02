// Five rows per particle of the capacity bucket, plus placement rows. Each render expands them for its own camera (Expand).

#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/QuadPattern.h"

#include <cstring>

namespace DCLF::Features::Particles
{
	namespace
	{
		// The quads are those the engine's own index list names (AE 77401).
		bool GeometrySource(Api::PaletteGeometrySource& a_source)
		{
			return Extensions::QuadPatternSource(a_source.units, a_source);
		}

		// The renders make the quads. Without a snapshot the block's rows stay zero.
		void SampleChunk(const Api::PaletteRowsChunk& a_chunk)
		{
			for (auto& write : a_chunk.writes)
				ParticleSnapshots::Hold(write);
		}

		ParticleSnapshots::Camera CameraOf(const Api::PaletteRowsCamera& a_camera)
		{
			ParticleSnapshots::Camera camera;
			if (!a_camera.valid)
				return camera;
			// Forward, up, right (SetCameraData's view data).
			const auto& r = a_camera.rotation;
			for (int i = 0; i < 3; ++i) {
				camera.forward[i] = r[i * 3 + 0];
				camera.up[i] = r[i * 3 + 1];
				camera.right[i] = r[i * 3 + 2];
			}
			std::memcpy(camera.eye, a_camera.eye, sizeof(camera.eye));
			camera.valid = true;
			return camera;
		}

		void Expand(const Api::PaletteRowsExpand& a_expand)
		{
			constexpr auto kRows = ParticleSnapshots::kRowsPerParticle;
			for (auto& write : a_expand.writes)
				write.liveRows = kRows * ParticleSnapshots::ExpandHeld(write.held, CameraOf(*write.camera), write.rows / kRows, write.liveRows / kRows, write.palette);
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		a_context.RegisterPaletteRows({ .name = "particles",
			.itemClass = Api::FrameValueItemClass::ParticleSystem,
			.rule = ParticleSnapshots::kBlockRule,
			.geometrySource = &GeometrySource,
			.beginRun = &BeginSnapshotRun<ParticleSnapshots::quadSnapshots>,
			.sampleChunk = &SampleChunk,
			.endRun = &EndSnapshotRun<ParticleSnapshots::quadSnapshots>,
			.expand = &Expand });
	}
}
