#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Diagnostics/Sections/Anchor.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"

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
			Waiting,  // for the anchor frame
			Picture,  // a worker reads it from the frame's copies
			Meshes,   // batches of their bytes: copied by the GPU, then checked by a worker
			Files     // a worker makes the texts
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
			Stage stage = Stage::Waiting;
			Clock::time_point start;
			std::shared_ptr<Job> job;

			bool wantsPicture = false;  // one is still expected
			std::string noPicture;      // why there is none
			ObjectPicture::Shot shot;
			std::optional<ObjectPicture::Picture> picture;

			// The anchor frame's.
			std::uint64_t askedFrame = 0, frame = 0;
			std::uint32_t snapshot = 0;
			json camera;
			float resolution[2]{ 1.0f, 1.0f };
			FrameScene scene;

			DrawnMeshes drawn;
			std::optional<Batch> batch;
			Totals totals;
			std::vector<Suspect> suspects;
			std::vector<File> files;
			std::string pools;
		};
		std::shared_ptr<Run> run;  // render thread
		bool (*runs)() = nullptr;
		constexpr const char* kScreenshot = "screenshot.png";

		constexpr const char* kReadme =
			"The meshes drawn in one frame, and whether the bytes they were drawn from are still the engine's.\n"
			"\n"
			"Start with: python tools/capture/capture.py pixel <capture folder or zip> <x> <y>\n"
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
			"history.txt         per mesh: when and by whom its vertices and indices were made, how often they moved, and its range in the index pool\n"
			"stale.tsv           every object in the scene, in view or not, that is drawn with another mesh than its shape has now. An object\n"
			"                    changed within the last frames can be here for that alone. frame.json says how many were compared.\n"
			"                    \"index pool\": whether its range there was copied from the index buffer it is drawn with\n"
			"shapes.txt          per drawn or stale object: when its shape was read, detached and given a mesh, and with which buffers\n"
			"pools.txt           both pools' counters\n"
			"bytes/              the bytes of suspect meshes, up to a size: the GPU's vertices and indices, and where\n"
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
				} catch (...) {
					job->error = "unknown error";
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
			j["screenshot"] = { { "file", kScreenshot }, { "askedAtRenderFrame", a_run.askedFrame }, { "frame", "the picture's: one Present gave both" } };
			j["snapshot"] = a_run.snapshot;
			j["camera"] = a_run.camera;
			if (picture) {
				// Below the display's resolution the frame fills the picture's top left part only.
				j["picture"] = { { "width", picture->width }, { "height", picture->height }, { "drawnWidth", std::lround(picture->width * a_run.resolution[0]) },
					{ "drawnHeight", std::lround(picture->height * a_run.resolution[1]) }, { "draws", picture->draws.size() }, { "drawsWithoutMesh", a_run.drawn.unmatched },
					{ "pipelines", picture->pipelines }, { "pipelinesFailed", picture->pipelinesFailed }, { "drawnWithoutPipeline", picture->pipelinesMissing } };
			} else
				j["picture"] = "skipped: " + a_run.noPicture;
			const auto& totals = a_run.totals;
			j["check"] = { { "meshes", a_run.drawn.meshes.size() }, { "objectLod", lod }, { "failed", totals.failed }, { "leaveTheirBound", leaves },
				{ "objectsCompared", a_run.scene.compared }, { "objectsStale", a_run.scene.stale.size() },
				{ "withoutChecksum", unchecked }, { "bytesRead", totals.bytes }, { "bytesKept", totals.keptBytes }, { "leftOutOfBytes", totals.leftOut },
				{ "notComparedWithEngine", totals.notCompared },
				{ "ms", MillisecondsSince(a_run.start) } };
			return ::Diagnostics::Capture::JsonText(j);
		}

		/** @brief The next meshes' bytes, or the end of the check when there are none left. */
		void NextBatch(std::size_t a_begin)
		{
			if (a_begin < run->drawn.meshes.size()) {
				run->batch = ReadMeshes(run->scene, run->drawn.meshes, a_begin);
				run->stage = Stage::Meshes;
				return;
			}
			run->batch.reset();
			run->pools = PoolsText();
			Pause(false);
			CompareWithEngine(run->scene, run->drawn.meshes, run->suspects, run->totals, run->files);
			OnWorker("capture meshes", [](Run& a_run) {
				WriteTables(a_run.scene, a_run.drawn, a_run.picture ? &*a_run.picture : nullptr, a_run.files);
				a_run.files.push_back({ "pools.txt", a_run.pools });
				a_run.files.push_back({ "README.txt", kReadme });
				a_run.files.push_back({ "frame.json", FrameText(a_run) });
			});
			run->stage = Stage::Files;
		}

		void NoteResults(::Diagnostics::Capture::Context& a_context)
		{
			std::string failed;
			for (const auto& mesh : run->drawn.meshes)
				if (mesh.Failed() && failed.size() < 2000)
					failed += fmt::format("\n  mesh {} of object {} ({} pixels{}): {}: {}", mesh.slot, mesh.objects[0], mesh.pixels, mesh.lod ? ", object LOD" : "", mesh.step, mesh.detail);
			a_context.Note("mesh/meshes.tsv", fmt::format("ok: {} failed of {} meshes", run->totals.failed, run->drawn.meshes.size()));
			a_context.Note("mesh/stale.tsv", fmt::format("ok: {} of {} objects drawn with another mesh than their shape's", run->scene.stale.size(), run->scene.compared));
			if (!run->scene.stale.empty())
				logger::warn("[DCLF] capture: {} of {} objects are drawn with another mesh than their shape has: mesh/stale.tsv", run->scene.stale.size(), run->scene.compared);
			a_context.Note("mesh/object-picture.bin", run->picture ? std::string("ok") : "skipped: " + run->noPicture);
			logger::info("[DCLF] capture: checked {} drawn meshes ({:.0f} MB, {:.0f} ms from the frame to the files): {} failed{}{}{}", run->drawn.meshes.size(), run->totals.bytes / 1048576.0,
				MillisecondsSince(run->start), run->totals.failed, run->picture ? "" : "; no object picture: ", run->picture ? "" : run->noPicture, failed);
		}

		/** @brief The next step, once the last one's work is done. True when the files are there. */
		bool Step()
		{
			auto& r = *run;
			switch (r.stage) {
			case Stage::Waiting:
				break;
			case Stage::Picture:
				if (JobDone()) {
					r.drawn = r.picture ? MeshesOf(r.scene, *r.picture) : MeshesInSets(r.scene);
					NextBatch(0);
				}
				break;
			case Stage::Meshes:
				if (r.job) {
					if (JobDone())
						NextBatch(r.batch->end);
				} else if (!r.batch->copy || r.batch->copy->Done())
					OnWorker("capture meshes", [](Run& a_run) { CheckMeshes(a_run.scene, a_run.drawn.meshes, *a_run.batch, a_run.totals, a_run.files, a_run.suspects); });
				break;
			case Stage::Files:
				return JobDone();
			}
			return false;
		}

		/** @brief Gives back what the anchor's Begin took. */
		void Stop()
		{
			if (!run)
				return;
			Pause(false);
			ObjectPicture::End();
			run.reset();
		}

		class Frame final : public ::Diagnostics::Anchor::Client
		{
		public:
			void Begin() override
			{
				Stop();
				if (!runs())
					return;
				run = std::make_shared<Run>();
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
				run->askedFrame = RenderFrame();
				globals::features::screenshotFeature.RequestCapture(a_context.Folder("mesh") / kScreenshot, 0, -1, a_context.Hold());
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
				if (r.wantsPicture)
					r.shot = ObjectPicture::Take();
				ObjectPicture::End();
			}
			void Cancel() override { Stop(); }
			std::optional<org::capture::CopyChoice> Choose(const org::capture::WriteInfo& a_info) const override { return ObjectPicture::Choose(a_info); }
			bool WantsInputs(std::string_view a_pass) const override { return ObjectPicture::WantsInputs(a_pass); }
		};

		class Section final : public ::Diagnostics::Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				return RenderGraphRuntime::Get().IsActive() && runs() ? std::string{} : "DCLF is not running its scene work on the render graph this session";
			}
			void Begin(::Diagnostics::Capture::Context& a_context) override
			{
				files.clear();
				const auto anchor = ::Diagnostics::Anchor::Last();
				if (!run || !anchor || !run->scene.tables) {
					a_context.Note("mesh/", run && anchor ? "skipped: the scene has no tables" : "skipped: no anchor frame was taken");
					Stop();
					return;
				}
				run->stage = Stage::Picture;
				if (!run->wantsPicture)
					return;
				if (!anchor->contents) {
					run->noPicture = "the frame's copies failed: " + anchor->noContents;
					return;
				}
				OnWorker("capture object picture", [contents = anchor->contents](Run& a_run) {
					ObjectPicture::Picture picture;
					if (ObjectPicture::Read(a_run.shot, *contents, picture, a_run.noPicture))
						a_run.picture = std::move(picture);
				});
			}
			bool Poll(::Diagnostics::Capture::Context& a_context) override
			{
				if (!run)
					return true;
				if (!Step())
					return false;
				NoteResults(a_context);
				files = std::move(run->files);
				run.reset();
				return true;
			}
			void Cancel() override
			{
				Stop();
				files.clear();
			}
			bool Armed() const override { return run != nullptr; }
			void Write(::Diagnostics::Capture::Writer& a_writer) override
			{
				for (const auto& [name, bytes] : std::exchange(files, {}))
					name.ends_with(".bin") ? a_writer.Binary("mesh/" + name, bytes, "mesh/files") : a_writer.Text("mesh/" + name, bytes, "mesh/files");
			}

		private:
			std::vector<File> files;
		};
	}

	void Install(bool (*a_runs)())
	{
		namespace Capture = ::Diagnostics::Capture;
		runs = a_runs;
		::Diagnostics::Anchor::Add(std::make_unique<Frame>());
		Capture::Register({ .name = "mesh/", .stage = Capture::Stage::Contents, .deadline = 60s, .order = Capture::kOrderMesh }, std::make_unique<Section>());
	}
}
