// The capture's mesh/ folder: the anchor frame's picture and scene, and the steps of the check after it. See MeshCapture.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		enum class Stage : std::uint8_t
		{
			Waiting,   // for the anchor frame
			Picture,   // a worker reads it from the frame's copies
			Damaging,  // CS_DCLF_MESH_DAMAGE's copy
			Meshes,    // batches of their bytes: copied by the GPU, then checked by a worker
			Writing,
			Done
		};

		/** @brief A worker's job. Its last act is done. */
		struct Job
		{
			std::atomic<bool> done{ false };
			std::string error;  // before done
		};

		/** @brief Everything of one capture. A job holds it, and touches the parts it was given while the render thread leaves them alone. */
		struct Run
		{
			std::filesystem::path dir;
			std::shared_ptr<const void> keep;  // of dir
			Stage stage = Stage::Waiting;
			Clock::time_point start;
			std::shared_ptr<Job> job;

			bool wantsPicture = false;  // one is still expected
			std::string noPicture;      // why there is none
			ObjectPicture::Shot shot;
			std::shared_ptr<const org::capture::ContentsRecord> contents;
			std::optional<ObjectPicture::Picture> picture;

			// The anchor frame's.
			std::uint64_t askedFrame = 0, frame = 0;
			std::uint32_t snapshot = 0;
			std::string screenshot;
			json camera;
			float resolution[2]{ 1.0f, 1.0f };
			FrameScene scene;

			DrawnMeshes drawn;
			std::string damageWish;  // CS_DCLF_MESH_DAMAGE
			Damage damage;
			std::optional<Batch> batch;
			Clock::time_point copyStart;
			Totals totals;
			std::vector<Suspect> suspects;
			std::vector<File> files;
			std::string pools;
			std::vector<std::pair<std::string, std::string>> notes;
		};
		std::shared_ptr<Run> run;  // render thread
		bool (*runs)() = nullptr;

		constexpr const char* kReadme =
			"The meshes drawn in one frame, and whether the bytes they were drawn from are still the engine's.\n"
			"\n"
			"Start with: python tools/read-mesh-capture.py <capture folder or zip> <x> <y>\n"
			"x and y are a pixel of the screenshot here. It prints the object there, its checks and its history. Without a pixel it lists\n"
			"the failed meshes.\n"
			"\n"
			"frame.json          the frame, the camera, what was checked and how long it took. \"picture\" says why when there is none\n"
			"screenshot.png      the picture's own frame, which is the capture's anchor: frame/b/ has its submissions and frame/contents.jsonl what its\n"
			"                    passes wrote\n"
			"object-picture.bin  three planes of width x height 32-bit words, top row first: the draw (0xFFFFFFFF: none), the triangle in it,\n"
			"                    and the depth's bits. With upscaling the frame fills its top left part, drawnWidth x drawnHeight in frame.json\n"
			"draws.csv           the draws the GPU made in the Z-prepass, by the picture's draw number: their object and mesh\n"
			"objects.tsv         the objects: name and parents, owner, bound, world matrix, drawn index ranges and material. \"the shape's\n"
			"                    mesh\" is \"same\" when the engine's shape has the buffers drawn, and else what it has instead\n"
			"meshes.tsv          the meshes (geometry slots) and their checks. \"step\" names what broke a failed one:\n"
			"                      upload           the vertices or indices on the GPU are not what the engine gave, and were never moved\n"
			"                      move             the same, and the geometry pool has moved them\n"
			"                      index pool copy  the range in the index pool, which every draw reads, is not the mesh's index buffer\n"
			"                      draw             the GPU drew it with a range, a buffer or a stride that is not the mesh's\n"
			"                      original         the engine's own indices name vertices past the mesh's last\n"
			"                    \"leaves its bound\" is a hint and no failure: some of the engine's own meshes do\n"
			"                    Failed meshes and those that leave their bound are also compared with the engine's own copy, others show \"-\"\n"
			"history.txt         per mesh: when its vertices and indices were made and moved, its ranges in the index pool, and for object LOD\n"
			"                    when its drawn ranges changed\n"
			"stale.tsv           every object in the scene, in view or not, that is drawn with another mesh than its shape has now. An object\n"
			"                    changed within the last frames can be here for that alone. frame.json says how many were compared\n"
			"shapes.txt          per drawn or stale object: when its shape was read, detached and given a mesh, and with which buffers\n"
			"pools.txt           both pools' counters, and what the history costs\n"
			"bytes/              the bytes of suspect meshes and of drawn object LOD, up to a size: the GPU's vertices and indices, and where\n"
			"                    they differ the index pool's indices and the engine's own copy. Indices have 16 bits, meshes.tsv has the stride\n"
			"\n"
			"The picture has what the GPU-driven Z-prepass draws: object LOD, terrain, statics, trees and skinned meshes. It has no grass, tree\n"
			"LOD, first person, decals, water, blended or effect draws. Cells the CPU-driven pipeline draws (interiors) have no picture: there the\n"
			"meshes of every object in a draw set are checked. A mesh outside the geometry pool, as a face, has no checksum to check.\n"
			"While the picture is taken the geometry pool moves nothing.\n";

		std::uint64_t RenderFrame() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		void Pause(bool a_on)
		{
			if (auto* pool = RenderGraphRuntime::Get().GeometryPool())
				pool->SetPaused(a_on);
		}

		json MatrixJson(const DirectX::SimpleMath::Matrix& a_matrix)
		{
			json rows = json::array();
			for (std::uint32_t r = 0; r < 4; ++r)
				rows.push_back({ a_matrix.m[r][0], a_matrix.m[r][1], a_matrix.m[r][2], a_matrix.m[r][3] });
			return rows;
		}

		/** @brief Runs a_work on a worker as the run's job. */
		void OnWorker(std::string_view a_name, std::function<void(Run&)> a_work)
		{
			run->job = std::make_shared<Job>();
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, a_name, [held = run, job = run->job, work = std::move(a_work)] {
				try {
					work(*held);
				} catch (const std::exception& e) {
					job->error = e.what();
				}
				job->done.store(true, std::memory_order_release);
			});
			if (!posted)
				throw std::runtime_error("the scheduler refused its work");
		}

		/** @brief Whether the run's job is done, or there is none. Throws what stopped it. */
		bool JobDone()
		{
			if (!run->job)
				return true;
			if (!run->job->done.load(std::memory_order_acquire))
				return false;
			const auto job = std::exchange(run->job, nullptr);
			if (!job->error.empty())
				throw std::runtime_error(job->error);
			return true;
		}

		std::string FrameText(const Run& a_run)
		{
			const auto* picture = a_run.picture ? &*a_run.picture : nullptr;
			std::uint32_t lod = 0, leaves = 0, unchecked = 0;
			for (const auto& mesh : a_run.drawn.meshes) {
				lod += mesh.lod ? 1u : 0u;
				leaves += mesh.leavesBound ? 1u : 0u;
				unchecked += mesh.vertices == Check::None ? 1u : 0u;
			}
			json j;
			j["renderFrame"] = a_run.frame;
			j["screenshot"] = { { "file", a_run.screenshot }, { "askedAtRenderFrame", a_run.askedFrame }, { "frame", "the picture's: one Present gave both" } };
			j["snapshot"] = a_run.snapshot;
			j["camera"] = a_run.camera;
			if (picture) {
				// Below the display's resolution the frame fills the picture's top left part only.
				j["picture"] = { { "width", picture->width }, { "height", picture->height }, { "drawnWidth", std::lround(picture->width * a_run.resolution[0]) },
					{ "drawnHeight", std::lround(picture->height * a_run.resolution[1]) }, { "draws", picture->draws.size() }, { "drawsWithoutMesh", a_run.drawn.unmatched },
					{ "pipelines", picture->pipelines }, { "pipelinesFailed", picture->pipelinesFailed }, { "drawnWithoutPipeline", picture->pipelinesMissing },
					{ "pipelineMs", picture->pipelineMs }, { "stageBytesHeldForIt", picture->stageBytes } };
			} else
				j["picture"] = "skipped: " + a_run.noPicture;
			const auto& totals = a_run.totals;
			j["check"] = { { "meshes", a_run.drawn.meshes.size() }, { "objectLod", lod }, { "failed", totals.failed }, { "leaveTheirBound", leaves },
				{ "objectsCompared", a_run.scene.compared }, { "objectsStale", a_run.scene.stale.size() },
				{ "withoutChecksum", unchecked }, { "bytesRead", totals.bytes }, { "bytesKept", totals.keptBytes }, { "leftOutOfBytes", totals.leftOut },
				{ "copyMs", totals.copyMs }, { "checkMs", totals.checkMs }, { "ms", std::chrono::duration<double, std::milli>(Clock::now() - a_run.start).count() } };
			if (!a_run.damage.what.empty())
				j["testDamage"] = a_run.damage.what;
			return j.dump(1);
		}

		/** @brief The folder's files. A worker's. */
		void WriteFolder(Run& a_run)
		{
			const auto* picture = a_run.picture ? &*a_run.picture : nullptr;
			WriteTables(a_run.scene, a_run.drawn, picture, a_run.files);
			AddText(a_run.files, "pools.txt", a_run.pools);
			AddText(a_run.files, "README.txt", kReadme);
			AddText(a_run.files, "frame.json", FrameText(a_run));
			std::filesystem::create_directories(a_run.dir / "bytes");
			bool all = true;
			for (const auto& file : a_run.files)
				all = Util::FileHelpers::WriteFileAtomically(a_run.dir / file.name, { reinterpret_cast<const char*>(file.bytes.data()), file.bytes.size() }, "capture") && all;
			a_run.files.clear();
			if (!all)
				throw std::runtime_error("a file could not be written");
		}

		/** @brief The next meshes' bytes, or the end of the check when there are none left. */
		void NextBatch(std::size_t a_begin)
		{
			if (a_begin < run->drawn.meshes.size()) {
				run->copyStart = Clock::now();
				run->batch = ReadMeshes(run->scene, run->drawn.meshes, a_begin);
				run->stage = Stage::Meshes;
				return;
			}
			run->batch.reset();
			run->pools = PoolsText();
			Pause(false);
			CompareWithEngine(run->scene, run->drawn.meshes, run->suspects, run->totals, run->files);
			OnWorker("capture meshes", [](Run& a_run) { WriteFolder(a_run); });
			run->stage = Stage::Writing;
		}

		void Finish()
		{
			std::string failed;
			for (const auto& mesh : run->drawn.meshes)
				if (mesh.Failed() && failed.size() < 2000)
					failed += fmt::format("\n  mesh {} of object {} ({} pixels{}): {}: {}", mesh.slot, mesh.objects[0], mesh.pixels, mesh.lod ? ", object LOD" : "", mesh.step, mesh.detail);
			run->notes.emplace_back("mesh/meshes.tsv", fmt::format("ok: {} failed of {} meshes", run->totals.failed, run->drawn.meshes.size()));
			run->notes.emplace_back("mesh/stale.tsv", fmt::format("ok: {} of {} objects drawn with another mesh than their shape's", run->scene.stale.size(), run->scene.compared));
			if (!run->scene.stale.empty())
				logger::warn("[DCLF] capture: {} of {} objects are drawn with another mesh than their shape has: mesh/stale.tsv", run->scene.stale.size(), run->scene.compared);
			run->notes.emplace_back("mesh/object-picture.bin", run->picture ? std::string("ok") : "skipped: " + run->noPicture);
			if (!run->damageWish.empty())
				run->notes.emplace_back("mesh/damage", (run->damage.read && run->totals.failed ? "ok: " : "failed: ") + run->damage.what);
			logger::info("[DCLF] capture: checked {} drawn meshes ({:.0f} MB, {:.0f} ms from the frame to the files): {} failed{}{}{}", run->drawn.meshes.size(), run->totals.bytes / 1048576.0,
				std::chrono::duration<double, std::milli>(Clock::now() - run->start).count(), run->totals.failed, run->picture ? "" : "; no object picture: ", run->picture ? "" : run->noPicture, failed);
			run->stage = Stage::Done;
		}

		void Step()
		{
			auto& r = *run;
			switch (r.stage) {
			case Stage::Waiting:
			case Stage::Done:
				return;
			case Stage::Picture:
				if (!JobDone())
					return;
				r.drawn = r.picture ? MeshesOf(r.scene, *r.picture) : MeshesInSets(r.scene);
				if (!r.damageWish.empty()) {
					r.damage.Start(r.scene, r.drawn, r.damageWish);
					logger::info("[DCLF] capture: CS_DCLF_MESH_DAMAGE {}", r.damage.what);
					if (r.damage.read) {
						r.stage = Stage::Damaging;
						return;
					}
				}
				return NextBatch(0);
			case Stage::Damaging:
				if (!r.damage.read->Done())
					return;
				r.damage.Shuffle();
				return NextBatch(0);
			case Stage::Meshes:
				if (!r.job) {
					if (r.batch->copy && !r.batch->copy->Done())
						return;
					r.totals.copyMs += std::chrono::duration<double, std::milli>(Clock::now() - r.copyStart).count();
					return OnWorker("capture meshes", [](Run& a_run) {
						const auto start = Clock::now();
						CheckMeshes(a_run.scene, a_run.drawn.meshes, *a_run.batch, a_run.totals, a_run.files, a_run.suspects);
						a_run.totals.checkMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
					});
				}
				if (JobDone())
					NextBatch(run->batch->end);
				return;
			case Stage::Writing:
				if (JobDone())
					Finish();
				return;
			}
		}

		/** @brief The object picture and the scene of the anchor frame. */
		class Frame final : public ::Diagnostics::Anchor::Client
		{
		public:
			void Begin() override
			{
				MeshCapture::Cancel();
				if (!runs())
					return;
				run = std::make_shared<Run>();
				if (auto damage = ::Switches::Value("CS_DCLF_MESH_DAMAGE"); damage == "index" || damage == "vertex")
					run->damageWish = std::move(damage);
				// What the frame drew stays where it is until its bytes are read.
				Pause(true);
				run->wantsPicture = ObjectPicture::Begin(run->noPicture);
			}
			bool Ready(bool a_late) override
			{
				if (!run)
					return true;
				if (run->wantsPicture) {
					const auto state = ObjectPicture::Poll();
					if (state != ObjectPicture::State::Ready) {
						if (state != ObjectPicture::State::Failed && !a_late)
							return false;
						run->noPicture = state == ObjectPicture::State::Failed ? ObjectPicture::Why() : "its pipelines or passes were not ready in time";
						run->wantsPicture = false;
					}
				}
				const auto* pool = RenderGraphRuntime::Get().GeometryPool();
				return !pool || pool->GetBatchState() == org::RangePool::BatchState::None;
			}
			void Armed(::Diagnostics::Capture::Context& a_context) override
			{
				if (!run)
					return;
				run->dir = a_context.Folder("mesh");
				run->keep = a_context.Hold();
				run->askedFrame = RenderFrame();
				run->screenshot = "screenshot.png";
				globals::features::screenshotFeature.RequestCapture(run->dir / run->screenshot, 0, -1, run->keep);
			}
			void Taken() override
			{
				if (!run)
					return;
				auto& r = *run;
				r.start = Clock::now();
				r.frame = RenderFrame();
				r.snapshot = Snapshot::CurrentId();
				const auto& camera = Snapshot::FrameCamera::Main();
				const auto& eye = camera.GetCameraPosAdjust();
				r.camera = { { "position", { eye.x, eye.y, eye.z } }, { "view", MatrixJson(camera.GetCameraView()) }, { "viewProjection", MatrixJson(camera.GetCameraViewProj()) } };
				r.resolution[0] = camera.GetDynamicResolutionParams1().x;
				r.resolution[1] = camera.GetDynamicResolutionParams1().y;
				r.scene = TakeScene();
				r.shot = ObjectPicture::Take();
				ObjectPicture::End();
			}
			void Cancel() override { MeshCapture::Cancel(); }
			std::optional<org::capture::CopyChoice> Choose(const org::capture::WriteInfo& a_info) const override { return ObjectPicture::Choose(a_info); }
			bool WantsInputs(std::string_view a_pass) const override { return ObjectPicture::WantsInputs(a_pass); }
		};
	}

	void Install(bool (*a_runs)())
	{
		runs = a_runs;
		::Diagnostics::Anchor::Add(std::make_unique<Frame>());
	}

	bool Active() { return run != nullptr; }

	bool Begin(const ::Diagnostics::Anchor::Result* a_anchor, std::string& a_why)
	{
		if (!run || !a_anchor || !run->scene.tables) {
			a_why = run && a_anchor ? "the scene has no tables" : "no anchor frame was taken";
			Cancel();
			return false;
		}
		run->contents = a_anchor->contents;
		run->stage = Stage::Picture;
		if (run->wantsPicture && !run->contents)
			run->noPicture = "the frame's copies failed: " + a_anchor->noContents;
		else if (run->wantsPicture)
			OnWorker("capture object picture", [](Run& a_run) {
				ObjectPicture::Picture picture;
				if (ObjectPicture::Read(a_run.shot, *a_run.contents, picture, a_run.noPicture))
					a_run.picture = std::move(picture);
				a_run.contents.reset();
			});
		return true;
	}

	bool OnPresent()
	{
		if (!run)
			return true;
		try {
			Step();
		} catch (const std::exception& e) {
			logger::error("[DCLF] capture: the mesh check failed: {}", e.what());
			run->notes.emplace_back("mesh/", fmt::format("failed: {}", e.what()));
			Pause(false);
			run->stage = Stage::Done;
		}
		return run->stage == Stage::Done;
	}

	std::vector<std::pair<std::string, std::string>> TakeNotes()
	{
		std::vector<std::pair<std::string, std::string>> notes;
		if (run)
			notes = std::move(run->notes);
		run.reset();
		return notes;
	}

	void Cancel()
	{
		if (!run)
			return;
		Pause(false);
		ObjectPicture::End();
		run.reset();
	}
}
