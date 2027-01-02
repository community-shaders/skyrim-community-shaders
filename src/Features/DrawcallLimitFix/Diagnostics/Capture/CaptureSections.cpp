#include "CaptureSections.h"
#include "ActorShapes.h"

#include "PoseCapture.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Diagnostics/Sections/Anchor.h"
#include "Diagnostics/Sections/Sections.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"
#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "Features/DrawcallLimitFix/Diagnostics/Reports/FrameSummary.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/FrameAudit.h"
#include "Features/DrawcallLimitFix/Diagnostics/TelemetryProfile.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterShapes.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"
#include "SceneRenderer/Gpu/Pipelines/ProgramFamilySlots.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Snapshot/FaceTint.h"
#include "Utils/Switches.h"

namespace DCLF::CaptureSections
{
	namespace
	{
		namespace Capture = ::Diagnostics::Capture;
		using Capture::Context;
		using Capture::Contributor;
		using Capture::Stage;
		using Capture::Writer;

		bool Installed() { return globals::features::drawcallLimitFix.Installed(); }

		constexpr const char* kNoSceneWork = "DCLF is not running its scene work this session";

		std::string JoinLines(const std::vector<std::string>& a_lines)
		{
			std::string text;
			for (const auto& line : a_lines)
				text += line + '\n';
			return text;
		}

		/** @brief Runs a_make on a_thread and keeps its text as the file a_name. */
		void AddFile(Context& a_context, Capture::Thread a_thread, const std::string& a_name, std::function<std::string()> a_make)
		{
			a_context.RunOn(a_thread, a_name, [a_name, make = std::move(a_make)](Capture::Answer& a_answer) { a_answer.File(a_name, make()); });
		}

		using LaneJob = std::function<void()>;
		::RenderGraph::Frame::EventQueue<LaneJob, 64>& LaneJobs()
		{
			static auto* jobs = new ::RenderGraph::Frame::EventQueue<LaneJob, 64>();
			return *jobs;
		}

		bool PostToSceneLane(std::string_view, LaneJob a_job)
		{
			if (!Installed())
				return false;
			LaneJobs().Push(std::move(a_job));
			WakeScenePass(SceneWake::FrameInput);
			return true;
		}

		/**
		 * @brief The reports with their full statistics, for the window before the capture's start and for the capture's own. Both are
		 * flushed into the log before the other sections read it.
		 */
		class ReportWindow final : public Contributor
		{
		public:
			void Begin(Context&) override
			{
				presents = 0;
				Reports::captureStatistics.store(true, std::memory_order_relaxed);
				Reports::Flush();
			}
			void End(Context&) override { Reports::Flush(); }
			bool Poll(Context& a_context) override
			{
				// The render thread's clock reports the flush within a Present, and the scene lane's at its next pass.
				if (++presents < 2 && !a_context.LastPoll())
					return false;
				Cancel();
				return true;
			}
			void Cancel() override { Reports::captureStatistics.store(false, std::memory_order_relaxed); }
			bool Armed() const override { return Reports::captureStatistics.load(std::memory_order_relaxed); }

		private:
			std::uint32_t presents = 0;  // since the window's end
		};

		class Telemetry final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				on = true;
				Diagnostics::StartTelemetry(a_context.Folder("telemetry"));
			}
			void End(Context&) override { write = Stop(); }
			void Cancel() override
			{
				(void)Stop();
				write = {};
			}
			bool Armed() const override { return on; }
			void Write(Writer&) override
			{
				if (const auto files = std::exchange(write, {}); files && !files())
					throw std::runtime_error("the telemetry files could not be written");
			}

		private:
			std::function<bool()> Stop() { return std::exchange(on, false) ? Diagnostics::EndTelemetry() : nullptr; }
			bool on = false;
			std::function<bool()> write;  // from End until the packaging
		};

		std::string FrameState(std::string_view a_label)
		{
			std::string text = fmt::format("DCLF capture {} snapshot, frame {}\n", a_label, Scene::FrameView::Get().SceneStep());
			const auto section = [&](std::string_view a_name, const std::vector<std::string>& a_lines) { text += fmt::format("\n[{}]\n", a_name) + JoinLines(a_lines); };
			section("integrations", Integrations::StatusLines());
			section("textures", { GpuTextures::Get().DescribeFailures() });
			if (!Installed())
				return text + "\nDCLF is not installed: no frame state.\n";
			section("this frame", Reports::FrameSummary());
			std::vector<std::string> executor;
			const auto stats = ::RenderGraph::Frame::SharedExecutor().GetStatistics();
			executor.push_back(fmt::format("jobs: accepted {}, completed {}, cancelled {}, rejected {}, failed {}", stats.accepted, stats.completed, stats.cancelled,
				stats.rejected, stats.failed));
			for (std::size_t d = 0; d < stats.queued.size(); ++d)
				executor.push_back(fmt::format("domain {}: queued {}, active {}, high water {}", d, stats.queued[d], stats.active[d], stats.highWater[d]));
			for (const auto& loop : ::RenderGraph::Frame::SharedExecutor().GetParallelForStatistics(false))
				executor.push_back(fmt::format("parallel for {}: {} calls, {} chunks ({} by helpers), {} blocked for {:.3f} ms in all (longest {:.3f} ms)", loop.name, loop.calls,
					loop.chunks, loop.helperChunks, loop.blocked, loop.blockedNanoseconds / 1e6, loop.maxBlockedNanoseconds / 1e6));
			section("scene executor (cumulative since start)", executor);
			return text;
		}

		/** @brief The state files in start/ and end/. */
		class SceneState final : public Contributor
		{
		public:
			void Begin(Context& a_context) override { Take(a_context, "start"); }
			void End(Context& a_context) override
			{
				Take(a_context, "end");
				AddFile(a_context, Capture::Thread::Game, "end/actor-shapes.tsv", &ActorShapes::Text);
				AddFile(a_context, Capture::Thread::Game, "end/face-tints.tsv", &Snapshot::FaceTint::Text);
				if (Installed())
					AddFile(a_context, Capture::Thread::Render, "end/drawn-audit.txt", &Diagnostics::AuditDrawnValues);
			}

		private:
			static void Take(Context& a_context, std::string a_label)
			{
				AddFile(a_context, Capture::Thread::Render, a_label + "/snapshot.txt", [&] { return FrameState(a_label); });
				if (!Installed())
					return a_context.Note(a_label + "/scene", fmt::format("skipped: {}", kNoSceneWork));
				a_context.RunOn(Capture::Thread::SceneLane, a_label + "/scene", [a_label](Capture::Answer& a_answer) {
					auto& coordinator = Scene::Coordinator::Get();
					if (a_label == "end")
						a_answer.File("end/left-out.tsv", coordinator.LeftOutText());
				});
			}
		};

		class Poses final : public Contributor
		{
		public:
			std::string Unavailable() const override { return ::Switches::Off("CS_CAPTURE_POSES") ? "CS_CAPTURE_POSES=0" : ""; }
			void Begin(Context&) override { PoseCapture::Begin(); }
			void End(Context&) override { result = PoseCapture::End(); }
			void Cancel() override
			{
				PoseCapture::Cancel();
				result = {};
			}
			bool Armed() const override { return PoseCapture::Recording(); }
			void Write(Writer& a_writer) override
			{
				const auto poses = std::exchange(result, {});
				if (a_writer.Binary("poses/poses.bin", { reinterpret_cast<const char*>(poses.bytes.data()), poses.bytes.size() }))
					a_writer.Note("poses/poses.bin", poses.state);
			}

		private:
			PoseCapture::Result result;
		};

		/** @brief pipelines.csv and stages.csv, with every pipeline and stage DCLF made this session, and compat.txt when the monitor is on. */
		class SessionReports final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				if (Diagnostics::PlayerParity::Active()) {
					const auto report = Diagnostics::PlayerParity::WriteReport(a_context.Folder() / "compat.txt");
					a_context.Note("compat.txt", (report.written ? "ok: " : "failed: ") + report.text);
				} else
					a_context.Note("compat.txt",
						Diagnostics::PlayerParity::kBuilt ? "skipped: the compatibility monitor is off" : "skipped: this build leaves the compatibility monitor out");
			}
			void Write(Writer& a_writer) override
			{
				auto& census = PipelineCensus::Census();
				a_writer.Text("pipelines.csv", census.PipelinesCsv());
				a_writer.Text("stages.csv", census.StagesCsv());
				a_writer.Note("pipelines.csv findings", fmt::format("{} pipelines with a depth test defect (logged as warnings), {} without early tests that could have them",
															census.Findings(), census.Advisories()));
				a_writer.Note("driver pipeline statistics", ::Switches::IsSet("DXVK_PIPELINE_STATS") ?
																"on: PipelineStats lines in logs/CommunityShaders.log, named as in pipelines.csv" :
																"off: set DXVK_PIPELINE_STATS=1 (or take an AMD profile capture) to log them");
			}
		};

		std::string DrawModeText(Pipeline a_pipeline)
		{
			return fmt::format("cull {}, pipeline {}, interiors {}, exteriors {}", std::to_underlying(ConfiguredCull()), PipelineName(a_pipeline),
				Draws::CpuPipelineForCell(a_pipeline, true) ? "cpu" : "gpu", Draws::CpuPipelineForCell(a_pipeline, false) ? "cpu" : "gpu");
		}

		const char* DrawPath()
		{
			const auto& pipelines = DrawPipelines::Get();
			if (!pipelines.Enabled())
				return "not set up";
			return pipelines.GpuDriven() ? "plain counted indirect draws per pipeline bucket" :
			                               "CPU-driven (no counted indirect draws)";
		}

		void FillEnvironment(json& a_json)
		{
			if (a_json["device"].is_object())
				a_json["device"]["dclfDrawPath"] = DrawPath();
			a_json["dclf"] = { { "installed", Installed() } };
			a_json["switches"] = SwitchSummary();
			a_json["reducedFeatures"] = ReducedFeatures();
			a_json["reportInterval"] = Reports::Interval();
			const auto& o = Diagnostics::Observe();
			const std::pair<const char*, bool> observers[] = { { "CS_DCLF_PARITY", o.parity }, { "CS_DCLF_STATS", o.stats },
				{ "CS_DCLF_RELEASE_GUARD", o.releaseGuard } };
			json set = json::array();
			for (const auto& [name, on] : observers)
				if (on)
					set.push_back(name);
			a_json["observers"] = std::move(set);
			if (AnyObserverSwitch())
				a_json["warning"] = "developer switches are set; several make the normal path slower";
			a_json["compatibilityMonitor"] = Diagnostics::PlayerParity::Active();
			if (!Installed())
				return;
			a_json["toggles"] = { { "requested", DrawModeText(PipelineSetting().Get()) }, { "active", DrawModeText(PipelineSetting().Adopted()) } };
			const auto conditions = Draws::AttachedGraphConditions();
			a_json["graph"] = { { "cpuPipeline", conditions.cpuPipeline }, { "interior", conditions.interior },
				{ "cpuForced", Draws::GpuPipelineSupported() == Draws::GpuPipelineSupport::None } };
			a_json["frame"] = Scene::FrameView::Get().SceneStep();
		}

		void RegisterColumns()
		{
			using Capture::Row;
			// The render-thread time is that of DCLF's frame points in the last finished frame. epochs_not_ready counts from the start of the report window.
			Capture::RegisterFrameColumns({ 10, { "dclf_render_thread_us", "scene_lag_frames", "epochs_not_ready" }, [](Row& a_row) {
											   const bool on = Installed();
											   const auto step = on ? Scene::FrameView::Get().SceneStep() : 0u, done = on ? IndirectDraws::Get().ScenePassDoneFrame() : 0u;
											   a_row.Whole(on ? static_cast<std::uint32_t>(FrameDriver::Get().LastFrameUs()) : 0u);
											   a_row.Whole(step > done ? step - done : 0u);
											   a_row.Whole(on ? IndirectDraws::Get().GetStats().notReady : 0u);
										   } });
			Capture::RegisterFrameColumns({ 30, { "loading", "running", "cpu_pipeline", "interior" }, [](Row& a_row) {
											   const bool on = Installed();
											   const auto conditions = on ? Draws::AttachedGraphConditions() : Draws::GraphConditions{};
											   a_row.Flag(on && Scene::FrameView::LoadPhaseNow() == Scene::LoadPhase::Loading);
											   a_row.Flag(on);
											   a_row.Flag(on && conditions.cpuPipeline);
											   a_row.Flag(on && conditions.interior);
										   } });
		}
	}

	void Install()
	{
		namespace Sections = ::Diagnostics::Sections;
		Sections::SetScene({ .step = [] { return Installed() ? std::optional(Scene::FrameView::Get().SceneStep()) : std::nullopt; }, .draws = &Installed });
		Sections::AddToEnvironment(&FillEnvironment);
		Capture::SetThread(Capture::Thread::SceneLane, &PostToSceneLane);
		Diagnostics::Subscribe<Diagnostics::ScenePoint::SceneLaneWork>(
			[](const Diagnostics::On<Diagnostics::ScenePoint::SceneLaneWork>&) { LaneJobs().Drain([](LaneJob a_job) { a_job(); }); });
		PoseCapture::Install();
		RegisterColumns();

		// The anchor frame's pictures are read against its poses.
		Capture::Register({ .name = "poses/poses.bin", .stage = Stage::AsPlayed }, std::make_unique<Poses>());

		// Reads the anchor frame, which frame/contents takes before this begins, and adds the object picture to it.
		Diagnostics::MeshCapture::Install(&Installed);

		Capture::Register({ .name = "reports", .order = Capture::kOrderReports }, std::make_unique<ReportWindow>());
		Capture::Register({ .name = "telemetry", .order = Capture::kOrderTelemetry }, std::make_unique<Telemetry>());
		Capture::Register({ .name = "scene" }, std::make_unique<SceneState>());
		Features::Water::Shapes::RegisterCapture(&Installed);
		Features::Portals::History::RegisterCapture();
		Capture::Register({ .name = "pipelines, compatibility", .stage = Stage::Finish }, std::make_unique<SessionReports>());
	}
}
