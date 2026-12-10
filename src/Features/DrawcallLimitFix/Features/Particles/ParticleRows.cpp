// The particle systems' palette rows class: five rows per particle of the capacity bucket, expanded from the snapshots each frame,
// plus placement rows, the quads' geometry slot and the frame's cameras. Natively each render expands them with the camera it draws
// with (Expand below), from the copies the sampling job holds; guest and D3D11 expand them in the sampling job with the game's camera.

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PaletteRows.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/Features/Particles/Particles.h"

#include <cmath>
#include <cstring>

namespace DCLF::Features::Particles
{
	namespace
	{
		// The main camera, and the first-person camera: the main camera's rotation at the first-person eye (DrawWorld +0x00, FUN_1414cb020).
		struct FrameCameras
		{
			ParticleSnapshots::Camera main, firstPerson;
		};

		// The first-person eye in the frame's globals: x, y, z, and 1 when it was there.
		constexpr std::uint32_t kEyeGlobals = 4;
		Api::FrameGlobalsSlot eyeSlot;  // install

		// The first-person eye, filled by FUN_1406452c0 before DCLF's frame start. Taken with the frame's globals on the game side.
		void CaptureEye(float* a_out)
		{
			if (const auto* eye = REL::Relocation<const float*>{ REL::Offset(Engine::Address::kDrawWorldEye) }.get()) {
				std::memcpy(a_out, eye, 3 * sizeof(float));
				a_out[3] = 1.0f;
			}
		}

		// A particle system draws the renderer's own quads (FUN_1414f2ad0 type 1), vertices pulled from its palette block. One slot per capacity bucket.
		bool GeometrySource(Api::PaletteGeometrySource& a_source)
		{
			const auto quads = a_source.units;
			const auto engineQuads = ParticleSnapshots::Get().EngineQuads();
			if (!engineQuads.vertices || !engineQuads.indices)
				return false;
			a_source.key = ParticleSnapshots::QuadSlotKey(quads);
			a_source.vertexBuffer = engineQuads.vertices;
			a_source.indexBuffer = engineQuads.indices;
			a_source.vertexDesc = ParticleSnapshots::kSlotVertexDesc;
			a_source.vertexCount = quads * 4;
			a_source.indexCount = quads * 6;
			return true;
		}

		void FrameStart()
		{
			ParticleSnapshots::Get().BeginFrame();
		}

		void Kick(const Api::PaletteRowsKick& a_kick)
		{
			auto& cameras = a_kick.input.As<FrameCameras>();
			cameras.main = ParticleSnapshots::Get().FrameCamera();
			// The first-person eye the frame's ticket took.
			cameras.firstPerson = cameras.main;
			const auto& globals = FrameGlobals::Current().features;
			if (eyeSlot && globals[eyeSlot.first + 3] != 0.0f && cameras.main.valid)
				std::memcpy(cameras.firstPerson.eye, &globals[eyeSlot.first], sizeof(cameras.firstPerson.eye));
		}

		// Follow is the producer's alone.
		void BeginRun(const Api::PaletteRowsRun& a_run)
		{
			auto& snapshots = ParticleSnapshots::Get();
			for (auto& item : a_run.items)
				item.state = snapshots.Follow(item.geometry);
		}

		// Particle data is never read here. Natively the quads are left to the renders: the write holds the snapshot and places the row.
		// Without a snapshot the block's rows stay zero: no quads.
		void SampleChunk(const Api::PaletteRowsChunk& a_chunk)
		{
			const auto& cameras = a_chunk.input.As<FrameCameras>();
			auto& snapshots = ParticleSnapshots::Get();
			for (auto& write : a_chunk.writes) {
				ParticleSnapshots::Expanded expanded;
				auto& record = *static_cast<ParticleSnapshots::Record*>(write.state);
				const std::uint32_t quads = write.rows / ParticleSnapshots::kRowsPerParticle;
				if (a_chunk.renderExpands)
					write.held = snapshots.Hold(record, quads, expanded);
				else
					snapshots.Expand(record, write.firstPerson ? cameras.firstPerson : cameras.main, quads, write.palette, expanded);
				if (!expanded.snapshot)
					continue;
				std::memcpy(write.world, expanded.world, sizeof(write.world));
				std::memcpy(write.bound, expanded.bound, sizeof(write.bound));
				write.placed = true;
				if (write.firstPerson) {
					const auto& eye = cameras.firstPerson.eye;
					const float dx = expanded.bound[0] - eye[0], dy = expanded.bound[1] - eye[1], dz = expanded.bound[2] - eye[2];
					a_chunk.NoteFirstPerson(expanded.particles, std::sqrt(dx * dx + dy * dy + dz * dz));
				}
			}
		}

		void EndRun(const Api::PaletteRowsRun&)
		{
			ParticleSnapshots::Get().EndRun();
		}

		// A render's expansion of the held snapshots, faced to the camera it draws with. The first-person camera is that camera's rotation
		// at the first-person eye of the render's ticket, as Kick builds it from the game's camera.
		void Expand(const Api::PaletteRowsExpand& a_expand)
		{
			ParticleSnapshots::Camera main;
			if (a_expand.camera.valid) {
				// The world rotation's columns: forward first, up second, right third (SetCameraData's view data, as BeginFrame reads them).
				const auto& r = a_expand.camera.rotation;
				for (int i = 0; i < 3; ++i) {
					main.forward[i] = r[i * 3 + 0];
					main.up[i] = r[i * 3 + 1];
					main.right[i] = r[i * 3 + 2];
				}
				std::memcpy(main.eye, a_expand.camera.eye, sizeof(main.eye));
				main.valid = true;
			}
			auto firstPerson = main;
			if (a_expand.globals && eyeSlot && main.valid) {
				const auto& globals = a_expand.globals->features;
				if (globals[eyeSlot.first + 3] != 0.0f)
					std::memcpy(firstPerson.eye, &globals[eyeSlot.first], sizeof(firstPerson.eye));
			}
			auto& snapshots = ParticleSnapshots::Get();
			constexpr auto kRows = ParticleSnapshots::kRowsPerParticle;
			for (auto& write : a_expand.writes)
				write.liveRows = kRows * snapshots.ExpandHeld(write.held, write.firstPerson ? firstPerson : main, write.rows / kRows, write.liveRows / kRows, write.palette);
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		eyeSlot = a_context.RegisterFrameGlobals({ .name = "first-person-eye", .floats = kEyeGlobals, .capture = &CaptureEye });
		a_context.RegisterPaletteRows({ .name = "particles",
			.itemClass = Api::FrameValueItemClass::ParticleSystem,
			.rule = ParticleSnapshots::kBlockRule,
			.geometrySource = &GeometrySource,
			.frameStart = &FrameStart,
			.kick = &Kick,
			.beginRun = &BeginRun,
			.sampleChunk = &SampleChunk,
			.endRun = &EndRun,
			.expand = &Expand });
	}
}
