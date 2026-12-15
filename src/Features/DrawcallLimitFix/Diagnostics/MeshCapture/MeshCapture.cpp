// The capture's mesh/ folder: when the picture is taken and the meshes are checked. See MeshCapture.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"

#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"

#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/HostAccess.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		// The picture's pipelines and the graph with its passes are made in the background. Past this the meshes are checked without.
		constexpr auto kPictureTimeout = std::chrono::seconds(20);
		constexpr std::uint32_t kMaxTakes = 5;

		enum class Stage : std::uint8_t
		{
			Waiting,  // for the picture's passes, and for a batch of the geometry pool's moves under way
			Taken,    // the next Present's frame has the picture
			Writing,
			Done
		};
		enum class Written : std::uint8_t
		{
			No,
			Yes,
			Failed
		};

		struct Run
		{
			std::filesystem::path dir;
			Stage stage = Stage::Waiting;
			Clock::time_point deadline = Clock::now() + kPictureTimeout;
			bool picture = false;   // one is still expected
			std::string noPicture;  // why there is none
			std::uint32_t takes = 0;
			std::string damage;   // CS_DCLF_MESH_DAMAGE, until it is done
			std::string damaged;  // what it did
			std::uint64_t askedFrame = 0;
			std::string screenshot;
			std::vector<std::pair<std::string, std::string>> notes;
			std::shared_ptr<std::atomic<Written>> written = std::make_shared<std::atomic<Written>>(Written::No);
		};
		std::unique_ptr<Run> run;  // render thread

		constexpr const char* kReadme =
			"The meshes drawn in one frame, and whether the bytes they were drawn from are still the engine's.\n"
			"\n"
			"Start with: python tools/read-mesh-capture.py <capture folder or zip> <x> <y>\n"
			"x and y are a pixel of the screenshot here. It prints the object there, its checks and its history. Without a pixel it lists\n"
			"the failed meshes.\n"
			"\n"
			"frame.json          the frame, the camera, what was checked and how long it took. \"picture\" says why when there is none\n"
			"screenshot.png      the picture's own frame. Later takes have a number, and frame.json names the one that counts\n"
			"object-picture.bin  three planes of width x height 32-bit words, top row first: the draw (0xFFFFFFFF: none), the triangle in it,\n"
			"                    and the depth's bits. With upscaling the frame fills its top left part, drawnWidth x drawnHeight in frame.json\n"
			"draws.csv           the draws the GPU made in the Z-prepass, by the picture's draw number: their object and mesh\n"
			"objects.tsv         the objects: name and parents, owner, bound, world matrix and drawn index ranges\n"
			"meshes.tsv          the meshes (geometry slots) and their checks. \"step\" names what broke a failed one:\n"
			"                      upload           the vertices or indices on the GPU are not what the engine gave, and were never moved\n"
			"                      move             the same, and the geometry pool has moved them\n"
			"                      index pool copy  the range in the index pool, which every draw reads, is not the mesh's index buffer\n"
			"                      draw             the GPU drew it with a range, a buffer or a stride that is not the mesh's\n"
			"                      original         the engine's own indices name vertices past the mesh's last\n"
			"                    \"leaves its bound\" is a hint and no failure: some of the engine's own meshes do\n"
			"history.txt         per mesh: when its vertices and indices were made and moved, its ranges in the index pool, and for object LOD\n"
			"                    when its drawn ranges changed\n"
			"pools.txt           both pools' counters, and what the history costs\n"
			"bytes/              the bytes of suspect meshes and of drawn object LOD, up to a size: the GPU's vertices and indices, and where\n"
			"                    they differ the index pool's indices and the engine's own copy. Indices have 16 bits, meshes.tsv has the stride\n"
			"\n"
			"The picture has what the GPU-driven Z-prepass draws: object LOD, terrain, statics, trees and skinned meshes. It has no grass, tree\n"
			"LOD, first person, decals, water, blended or effect draws. Cells the CPU-driven pipeline draws (interiors) have no picture: there the\n"
			"meshes of every object in a draw set are checked. A mesh outside the geometry pool, as a face, has no checksum to check.\n"
			"While the picture is taken the geometry pool moves nothing.\n";

		std::uint64_t RenderFrame() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		/** @brief Waits until the GPU has done everything submitted so far. Throws when it does not. */
		void WaitForGpu()
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			if (!host)
				throw std::runtime_error("the render graph is gone");
			runtime.FlushPendingStreamWork();
			runtime.DrainSubmissions("the capture's mesh check", true);
			if (!org::host::SubmittedPoint(*host).Wait(kGpuTimeoutMs))
				throw std::runtime_error("the GPU did not finish its work in time");
		}

		/** @brief Gives back what the picture and the checks hold. */
		void Release()
		{
			if (auto* pool = RenderGraphRuntime::Get().GeometryPool())
				pool->SetPaused(false);
			ObjectPicture::End();
		}

		void TakeScreenshot()
		{
			run->screenshot = run->takes > 1 ? fmt::format("screenshot-{}.png", run->takes) : "screenshot.png";
			globals::features::screenshotFeature.RequestCapture(run->dir / run->screenshot);
		}

		void TakePicture()
		{
			++run->takes;
			run->askedFrame = RenderFrame();
			ObjectPicture::Clear();
			if (run->damage.empty())
				TakeScreenshot();
			run->stage = Stage::Taken;
		}

		json MatrixJson(const DirectX::SimpleMath::Matrix& a_matrix)
		{
			json rows = json::array();
			for (std::uint32_t r = 0; r < 4; ++r)
				rows.push_back({ a_matrix.m[r][0], a_matrix.m[r][1], a_matrix.m[r][2], a_matrix.m[r][3] });
			return rows;
		}

		void Write(std::vector<File> a_files)
		{
			run->stage = Stage::Writing;
			auto files = std::make_shared<std::vector<File>>(std::move(a_files));
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "DCLF capture meshes", [files, dir = run->dir, written = run->written] {
				bool all = true;
				try {
					std::filesystem::create_directories(dir / "bytes");
					for (const auto& file : *files)
						all = Util::FileHelpers::WriteFileAtomically(dir / file.name, { reinterpret_cast<const char*>(file.bytes.data()), file.bytes.size() }, "DCLF capture") && all;
				} catch (const std::exception&) {
					all = false;
				}
				written->store(all ? Written::Yes : Written::Failed, std::memory_order_release);
			});
			if (!posted)
				run->written->store(Written::Failed, std::memory_order_release);
		}

		/** @brief Checks the meshes of the frame just presented and writes the folder. The GPU is idle. a_picture may be null. */
		void Examine(const ObjectPicture::Picture* a_picture)
		{
			const auto start = Clock::now();
			const auto& tables = Scene::FrameView::Get().GetTables();
			const auto* pool = Pool();
			auto drawn = a_picture ? MeshesOf(tables, pool, *a_picture) : MeshesInSets(tables, pool);
			std::vector<File> files;
			// Object LOD first and by pixels, which is the order the kept bytes fill up in.
			std::ranges::stable_sort(drawn.meshes, [](const Mesh& a_a, const Mesh& a_b) { return a_a.lod != a_b.lod ? a_a.lod : a_a.pixels > a_b.pixels; });
			const auto totals = CheckMeshes(tables, pool, drawn.meshes, files);
			WriteTables(tables, pool, drawn, a_picture, files);
			AddText(files, "README.txt", kReadme);

			std::uint32_t lod = 0, leaves = 0, unchecked = 0;
			std::string failed;
			for (const auto& mesh : drawn.meshes) {
				lod += mesh.lod ? 1u : 0u;
				leaves += mesh.leavesBound ? 1u : 0u;
				unchecked += mesh.vertices == Check::None ? 1u : 0u;
				if (mesh.Failed() && failed.size() < 2000)
					failed += fmt::format("\n  mesh {} of object {} ({} pixels{}): {}: {}", mesh.slot, mesh.objects[0], mesh.pixels, mesh.lod ? ", object LOD" : "", mesh.step, mesh.detail);
			}
			json j;
			j["renderFrame"] = RenderFrame();
			j["screenshot"] = { { "file", run->screenshot }, { "askedAtRenderFrame", run->askedFrame },
				{ "frame", a_picture ? "the picture's: one Present gave both" : "the Present after the meshes were read" } };
			j["snapshot"] = Snapshot::CurrentId();
			const auto& camera = Snapshot::FrameCamera::Main();
			const auto& eye = camera.GetCameraPosAdjust();
			j["camera"] = { { "position", { eye.x, eye.y, eye.z } }, { "view", MatrixJson(camera.GetCameraView()) }, { "viewProjection", MatrixJson(camera.GetCameraViewProj()) } };
			if (a_picture) {
				// Below the display's resolution the frame fills the picture's top left part only.
				const auto& resolution = camera.GetDynamicResolutionParams1();
				j["picture"] = { { "width", a_picture->width }, { "height", a_picture->height }, { "drawnWidth", std::lround(a_picture->width * resolution.x) },
					{ "drawnHeight", std::lround(a_picture->height * resolution.y) }, { "draws", a_picture->draws.size() }, { "drawsWithoutMesh", drawn.unmatched },
					{ "pipelines", a_picture->pipelines }, { "pipelinesFailed", a_picture->pipelinesFailed }, { "drawnWithoutPipeline", a_picture->pipelinesMissing },
					{ "pipelineMs", a_picture->pipelineMs }, { "stageBytesHeldForIt", a_picture->stageBytes } };
			} else
				j["picture"] = "skipped: " + run->noPicture;
			const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
			j["check"] = { { "meshes", drawn.meshes.size() }, { "objectLod", lod }, { "failed", totals.failed }, { "leaveTheirBound", leaves },
				{ "withoutChecksum", unchecked }, { "bytesRead", totals.bytes }, { "bytesKept", totals.keptBytes }, { "leftOutOfBytes", totals.leftOut },
				{ "copyMs", totals.copyMs }, { "checkMs", totals.checkMs }, { "ms", ms } };
			if (!run->damaged.empty())
				j["testDamage"] = run->damaged;
			AddText(files, "frame.json", j.dump(1));
			run->notes.emplace_back("mesh/meshes.tsv", fmt::format("ok: {} meshes checked, {} failed", drawn.meshes.size(), totals.failed));
			run->notes.emplace_back("mesh/object-picture.bin", a_picture ? std::string("ok") : "skipped: " + run->noPicture);
			logger::info("[DCLF] capture: checked {} drawn meshes ({} object LOD, {:.0f} MB, {:.0f} ms): {} failed, {} leave their bound{}{}", drawn.meshes.size(), lod,
				totals.bytes / 1048576.0, ms, totals.failed, leaves, a_picture ? std::string() : "; no object picture: " + run->noPicture, failed);
			Release();
			Write(std::move(files));
		}

		void Wait()
		{
			const bool late = Clock::now() > run->deadline;
			if (run->picture) {
				const auto state = ObjectPicture::Poll();
				if (state != ObjectPicture::State::Ready) {
					if (state != ObjectPicture::State::Failed && !late)
						return;
					run->noPicture = state == ObjectPicture::State::Failed ? ObjectPicture::Why() : "its pipelines or passes were not ready in time";
					run->picture = false;
				}
			}
			const auto* pool = RenderGraphRuntime::Get().GeometryPool();
			if (pool && pool->GetBatchState() != org::RangePool::BatchState::None && !late)
				return;
			WaitForGpu();
			if (run->picture) {
				TakePicture();
				return;
			}
			run->askedFrame = RenderFrame();
			TakeScreenshot();
			Examine(nullptr);
		}

		void Look()
		{
			WaitForGpu();
			ObjectPicture::Picture picture;
			if (!ObjectPicture::Read(picture, run->noPicture)) {
				if (run->takes < kMaxTakes) {
					TakePicture();
					return;
				}
				Examine(nullptr);
				return;
			}
			if (!run->damage.empty()) {
				const auto& tables = Scene::FrameView::Get().GetTables();
				run->damaged = Damage(tables, Pool(), MeshesOf(tables, Pool(), picture), std::exchange(run->damage, {}));
				logger::info("[DCLF] capture: CS_DCLF_MESH_DAMAGE {}", run->damaged);
				run->takes = 0;
				TakePicture();
				return;
			}
			Examine(&picture);
		}
	}

	void Begin(std::filesystem::path a_dir)
	{
		Cancel();
		run = std::make_unique<Run>();
		run->dir = std::move(a_dir);
		if (auto damage = ::Switches::Value("CS_DCLF_MESH_DAMAGE"); damage == "index" || damage == "vertex")
			run->damage = std::move(damage);
		if (auto* pool = RenderGraphRuntime::Get().GeometryPool())
			pool->SetPaused(true);
		run->picture = ObjectPicture::Begin(run->noPicture);
	}

	bool OnPresent()
	{
		if (!run)
			return true;
		try {
			if (run->stage == Stage::Waiting)
				Wait();
			else if (run->stage == Stage::Taken)
				Look();
			else if (run->stage == Stage::Writing) {
				const auto written = run->written->load(std::memory_order_acquire);
				if (written == Written::Failed)
					run->notes.emplace_back("mesh/", "failed: a file could not be written");
				if (written != Written::No)
					run->stage = Stage::Done;
			}
		} catch (const std::exception& e) {
			logger::error("[DCLF] capture: the mesh check failed: {}", e.what());
			run->notes.emplace_back("mesh/", fmt::format("failed: {}", e.what()));
			Release();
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
		Release();
		run.reset();
	}
}
