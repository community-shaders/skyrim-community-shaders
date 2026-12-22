#include "CaptureSections.h"

#include "PoseCapture.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Diagnostics/Sections/Anchor.h"
#include "Diagnostics/Sections/IntelPanel.h"
#include "Diagnostics/Sections/Sections.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/CullHistory.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"
#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "Features/DrawcallLimitFix/Diagnostics/Reports/FrameSummary.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/FrameAudit.h"
#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenCapture.h"
#include "Features/DrawcallLimitFix/Diagnostics/TelemetryProfile.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeCensus.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterShapes.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterTrace.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"
#include "SceneRenderer/Gpu/Pipelines/ProgramFamilySlots.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Main/PassStatsCapture.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <iterator>

namespace DCLF::CaptureSections
{
	namespace
	{
		namespace Capture = ::Diagnostics::Capture;
		using Capture::Context;
		using Capture::Contributor;
		using Capture::Files;
		using Capture::Perturbs;
		using Capture::Section;
		using Capture::Stage;
		using Capture::Writer;
		using namespace std::chrono_literals;

		DrawcallLimitFix::CaptureInfo Dclf() { return globals::features::drawcallLimitFix.GetCaptureInfo(); }
		bool Installed() { return Dclf().installed; }

		/** @brief Whether DCLF does its scene work and draws this session. */
		bool Runs()
		{
			const auto dclf = Dclf();
			return dclf.installed && dclf.unavailableReason.empty();
		}

		constexpr const char* kNoSceneWork = "DCLF is not running its scene work this session";

		std::string JoinLines(const std::vector<std::string>& a_lines)
		{
			std::string text;
			for (const auto& line : a_lines)
				text += line + '\n';
			return text;
		}

		void AddFiles(Files& a_files, const std::string& a_folder, std::vector<std::pair<std::string, std::string>> a_from)
		{
			for (auto& [name, text] : a_from)
				a_files.push_back({ a_folder + name, std::move(text) });
		}

		// ---- The scene lane's jobs. ----

		using LaneJob = std::function<void()>;
		::RenderGraph::Frame::EventQueue<LaneJob, 64>& LaneJobs()
		{
			static auto* jobs = new ::RenderGraph::Frame::EventQueue<LaneJob, 64>();
			return *jobs;
		}

		bool PostToSceneLane(std::string_view, LaneJob a_job)
		{
			if (!Runs())
				return false;
			LaneJobs().Push(std::move(a_job));
			WakeScenePass(SceneWake::FrameInput);
			return true;
		}

		// ---- The sections. ----

		/**
		 * @brief The reports with their full statistics: the window before the capture's start, and the capture's own. Both are flushed into
		 * the log before the others look.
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
				Diagnostics::TelemetryPhase("capture", a_context.Folder("telemetry"));
			}
			void End(Context&) override { Stop(); }
			void Cancel() override { Stop(); }
			bool Armed() const override { return on; }

		private:
			void Stop()
			{
				if (std::exchange(on, false))
					Diagnostics::TelemetryPhase("off");
			}
			bool on = false;
		};

		std::string FrameState(std::string_view a_label)
		{
			std::string text = fmt::format("DCLF capture {} snapshot, frame {}\n", a_label, Scene::FrameView::Get().SceneStep());
			const auto section = [&](std::string_view a_name, const std::vector<std::string>& a_lines) { text += fmt::format("\n[{}]\n", a_name) + JoinLines(a_lines); };
			section("integrations", Integrations::StatusLines());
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
			auto growth = Fades::RenderGrowthLines();
			std::ranges::move(Integrations::AdvancedSkin::GrowthLines(), std::back_inserter(growth));
			section("render-thread growth", growth);
			const auto skins = SkinPartitionWatch::GetCounts();
			section("skin partition watch (RaceMenu's morph copies)",
				{ fmt::format("copies since start {} (watches ended by a capture of the copy {}, by its free {}), watched now {}", skins.copies, skins.captured, skins.freed,
					skins.watched) });
			return text;
		}

		/** @brief snapshot.txt, drawn-audit.txt and the scene lane's fades.json and scene-growth.txt, at the window's start and end. */
		class SceneState final : public Contributor
		{
		public:
			void Begin(Context& a_context) override { Take(a_context, "start"); }
			void End(Context& a_context) override { Take(a_context, "end"); }

		private:
			static void Take(Context& a_context, std::string a_label)
			{
				a_context.RunOn(Capture::Thread::Render, a_label + "/snapshot.txt", [&](Capture::Answer& a_answer) { a_answer.File(a_label + "/snapshot.txt", FrameState(a_label)); });
				// What the frame draws with, from CS's own copies: broken transforms, exploded skins, texture bindings that disagree with their imports.
				if (Installed())
					a_context.RunOn(Capture::Thread::Render, a_label + "/drawn-audit.txt",
						[&](Capture::Answer& a_answer) { a_answer.File(a_label + "/drawn-audit.txt", Diagnostics::AuditDrawnValues()); });
				if (!Runs())
					return a_context.Note(a_label + "/scene", fmt::format("skipped: {}", kNoSceneWork));
				a_context.RunOn(Capture::Thread::SceneLane, a_label + "/scene", [a_label](Capture::Answer& a_answer) {
					auto& coordinator = Scene::Coordinator::Get();
					a_answer.File(a_label + "/fades.json", coordinator.FadeCensus().dump(1));
					a_answer.File(a_label + "/scene-growth.txt", JoinLines(coordinator.SceneGrowthLines()));
				});
			}
		};

		/** @brief screen/: which screen buffer has the wrong size and which pass made it (Diagnostics/Screen/ScreenCapture.h). */
		class ScreenBuffers final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				anchor = ::Diagnostics::Anchor::Last();
				if (anchor)
					history = ::RenderGraph::Frame::SizeHistory::Take();
				else
					a_context.Note("screen/", "skipped: no anchor frame was taken");
			}
			void Cancel() override { anchor.reset(); }
			void Write(Writer& a_writer) override
			{
				const auto taken = std::exchange(anchor, nullptr);
				if (!taken)
					return;
				for (const auto& [name, bytes] : Screen::Files(*taken, std::move(history))) {
					const bool picture = name.ends_with(".png") || name.ends_with(".jpg");
					picture ? a_writer.Binary("screen/" + name, bytes) : a_writer.Text("screen/" + name, bytes);
					// Its first line is the number of findings.
					if (name == "summary.txt")
						a_writer.Note("screen/findings", "ok: " + bytes.substr(0, bytes.find('\n')));
				}
			}

		private:
			std::shared_ptr<const ::Diagnostics::Anchor::Result> anchor;
			::RenderGraph::Frame::SizeHistory::History history;
		};

		/** @brief mesh/: what the anchor frame's meshes were drawn from against what the engine gave (Diagnostics/MeshCapture/MeshCapture.h). */
		class Meshes final : public Contributor
		{
		public:
			std::string Unavailable() const override
			{
				return RenderGraphRuntime::Get().IsActive() && Runs() ? std::string{} : "DCLF is not running its scene work on the render graph this session";
			}
			void Begin(Context& a_context) override
			{
				std::string why;
				if (!Diagnostics::MeshCapture::Begin(::Diagnostics::Anchor::Last().get(), why))
					a_context.Note("mesh/", "skipped: " + why);
			}
			bool Poll(Context& a_context) override
			{
				if (!Diagnostics::MeshCapture::OnPresent())
					return false;
				for (auto& [section, state] : Diagnostics::MeshCapture::TakeNotes())
					a_context.Note(std::move(section), std::move(state));
				return true;
			}
			void Cancel() override { Diagnostics::MeshCapture::Cancel(); }
			bool Armed() const override { return Diagnostics::MeshCapture::Active(); }
		};

		/** @brief pass-stats.csv: the main passes' pipeline statistics, per pass kind the mean of each run's last results over the samples. */
		class PassStatistics final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				sum = {};
				samples = presents = 0;
				on = Runs();
				if (on)
					PassStatsCapture::active.store(true, std::memory_order_relaxed);
				else
					a_context.Note("pass-stats.csv", fmt::format("skipped: {}", kNoSceneWork));
			}
			void Sample(Context&) override
			{
				if (!on || presents++ % 10)
					return;
				const auto stats = PassStatsCapture::Read();
				if (!stats.available)
					return;
				sum.available = true;
				for (std::size_t kind = 0; kind < stats.sums.size(); ++kind) {
					for (std::size_t field = 0; field < stats.sums[kind].size(); ++field)
						sum.sums[kind][field] += stats.sums[kind][field];
					sum.runs[kind] += stats.runs[kind];
					sum.notRun[kind] += stats.notRun[kind];
				}
				// Counted since the session started, so the latest sample holds them.
				sum.recorded = stats.recorded;
				sum.rangesUsed = stats.rangesUsed;
				sum.rangesRefused = stats.rangesRefused;
				++samples;
			}
			void End(Context&) override { Cancel(); }
			void Cancel() override { PassStatsCapture::active.store(false, std::memory_order_relaxed); }
			bool Armed() const override { return PassStatsCapture::active.load(std::memory_order_relaxed); }
			void Write(Writer& a_writer) override
			{
				a_writer.Manifest("passStatsSamples", samples);
				if (!on)
					return;
				if (!sum.available)
					return a_writer.Note("pass-stats.csv", "skipped: no pipeline statistics query pool on this device");
				a_writer.Text("pass-stats.csv", Csv());
				a_writer.Note("pass-stats.csv ranges", fmt::format("{} run ranges used, {} runs refused one", sum.rangesUsed, sum.rangesRefused));
			}

		private:
			std::string Csv() const
			{
				std::string out = "pass,samples,runs,ranges_not_run,recordings";
				for (const auto* field : PassStatsCapture::kFieldNames)
					out += fmt::format(",{}_per_run", field);
				out += '\n';
				for (std::size_t kind = 0; kind < PassStatsCapture::kKindNames.size(); ++kind) {
					out += fmt::format("{},{},{},{},{}", PassStatsCapture::kKindNames[kind], samples, sum.runs[kind], sum.notRun[kind], sum.recorded[kind]);
					for (std::size_t field = 0; field < PassStatsCapture::kFieldNames.size(); ++field)
						out += sum.runs[kind] ? fmt::format(",{:.0f}", double(sum.sums[kind][field]) / double(sum.runs[kind])) : std::string(",");
					out += '\n';
				}
				return out;
			}

			bool on = false;
			PassStatsCapture::Sample sum;
			std::uint32_t samples = 0, presents = 0;
		};

		/** @brief poses/: every nearby character's skeleton, skins and poses, from before the pictures of the screen buffers (PoseCapture.h). */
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

		/** @brief portals.txt: one portal dump, at the window's first walk of a portal graph with rooms, and the room placements of the player's cell. */
		class PortalDump final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				cell->store(0, std::memory_order_relaxed);
				waiting = true;
				Features::Portals::CaptureDump::Request(a_context.Id());
			}
			void End(Context& a_context) override
			{
				// A dump no walk took by now is not taken. One taken waits for its roots.
				Features::Portals::CaptureDump::EndWindow();
				a_context.RunOn(Capture::Thread::Game, "portals.txt", [cell = cell](Capture::Answer&) {
					if (const auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
						if (const auto* parent = player->GetParentCell())
							cell->store(parent->GetFormID(), std::memory_order_relaxed);
				});
			}
			bool Poll(Context& a_context) override
			{
				if (!Features::Portals::CaptureDump::Settled() && !a_context.LastPoll())
					return false;
				dump = Features::Portals::CaptureDump::Take(a_context.Id());
				waiting = false;
				return true;
			}
			void Cancel() override
			{
				Features::Portals::CaptureDump::Cancel();
				waiting = false;
				dump = {};
			}
			bool Armed() const override { return waiting; }
			void Write(Writer& a_writer) override
			{
				const auto place = cell->load(std::memory_order_relaxed);
				if (dump.text.empty() && !Features::Portals::CaptureDump::HasPlacements(place))
					return a_writer.Note("portals.txt", "skipped: " + dump.absent);
				auto text = dump.text.empty() ? fmt::format("DCLF capture {}: no portal dump: {}.\n", a_writer.Id(), dump.absent) : std::exchange(dump.text, {});
				text += "\n[room placements]\n" + Features::Portals::CaptureDump::PlacementText(place);
				a_writer.Text("portals.txt", std::move(text));
			}

		private:
			const std::shared_ptr<std::atomic<std::uint32_t>> cell = std::make_shared<std::atomic<std::uint32_t>>(0);  // its form ID, zero without one
			Features::Portals::CaptureDump::Taken dump;
			bool waiting = false;  // the dump was asked for and not taken
		};

		/** @brief portals/: the walks, drawn views, shadow lights and graph, a row for each frame of the window. */
		class PortalRows final : public Contributor
		{
		public:
			void Begin(Context& a_context) override { Features::Portals::History::Begin(a_context.Id()); }
			void End(Context&) override { Features::Portals::History::End(); }
			bool Poll(Context&) override
			{
				rows = Features::Portals::History::Take();
				return true;
			}
			void Cancel() override
			{
				Features::Portals::History::Cancel();
				rows.reset();
			}
			bool Armed() const override { return Features::Portals::History::Active(); }
			void Write(Writer& a_writer) override
			{
				const auto recording = std::exchange(rows, nullptr);
				if (!recording)
					return a_writer.Note("portals/", "skipped: no portal history was recorded");
				Files files;
				AddFiles(files, "portals/", Features::Portals::History::Files(*recording));
				Capture::WriteFiles(a_writer, std::move(files));
			}

		private:
			std::shared_ptr<Features::Portals::History::Recording> rows;
		};

		/**
		 * @brief shadows/: the sun trace's rows and its shot set, three shots of the shadow mask that show both sun cascades' maps and name a
		 * caster flattened across one. The lighting is wrong on the renders they take. Native only, where the world masks are CS's.
		 */
		class Shadows final : public Contributor
		{
		public:
			std::string Unavailable() const override
			{
				return Installed() && ::RenderGraph::Engine::Native::Active() ? "" : "native modes only (the sun trace runs from native's world masks)";
			}
			void Begin(Context& a_context) override
			{
				Features::ShadowMask::BeginSunTrace(a_context.Folder("shadows"), a_context.Hold());
				audit.clear();
			}
			void End(Context& a_context) override
			{
				Features::ShadowMask::EndSunTrace();
				// The slot table the shots' object slots are read against, and the frame's rows and palettes against the engine now.
				a_context.Note("shadows/slots.txt",
					Diagnostics::WriteSlotTable(a_context.Folder("shadows") / "slots.txt") ? "ok" : "failed: could not write the file");
				audit = Diagnostics::AuditFrameRows() + '\n' + Diagnostics::AuditFramePalettes() + '\n';
			}
			// The set's last shot may still be on its way to its file.
			bool Poll(Context& a_context) override { return !globals::features::screenshotFeature.ScriptedCapturesPending() || a_context.LastPoll(); }
			void Cancel() override
			{
				if (Features::ShadowMask::SunTraceRecording())
					Features::ShadowMask::EndSunTrace();
			}
			bool Armed() const override { return Features::ShadowMask::SunTraceRecording(); }
			void Write(Writer& a_writer) override
			{
				const auto written = [&](const std::string& a_file, const char* a_missing) {
					std::error_code error;
					a_writer.Note(a_file, std::filesystem::exists(a_writer.Folder() / a_file, error) ? "ok" : a_missing);
				};
				written("shadows/sun.csv", "failed: not written");
				for (const auto* part : { "low", "mid", "high" })
					written(fmt::format("shadows/mask-slots-{}.png", part), "failed: the shot was not taken in the window");
				a_writer.Text("shadows/audit.txt", std::exchange(audit, {}));
			}

		private:
			std::string audit;
		};

		/** @brief water/: what moves the water's surface, and every tracked water shape with why one was not drawn. */
		class Water final : public Contributor
		{
		public:
			std::string Unavailable() const override { return Installed() ? std::string{} : "DCLF is not installed"; }
			void Begin(Context&) override
			{
				files.clear();
				reading = false;
				Features::Water::Trace::Begin();
				Features::Water::Shapes::Begin();
			}
			void End(Context&) override
			{
				AddFiles(files, "water/", Features::Water::Trace::End());
				Features::Water::Shapes::End();
				reading = true;
			}
			bool Poll(Context& a_context) override
			{
				// Within the window there is nothing to wait for.
				if (!reading)
					return true;
				if (!Features::Water::Shapes::Read() && !a_context.LastPoll())
					return false;
				AddFiles(files, "water/", Features::Water::Shapes::Files());
				reading = false;
				return true;
			}
			void Cancel() override
			{
				if (Features::Water::Trace::Active())
					(void)Features::Water::Trace::End();
				Features::Water::Shapes::Cancel();
				reading = false;
				files.clear();
			}
			bool Armed() const override { return reading || Features::Water::Trace::Active() || Features::Water::Shapes::Active(); }
			void Write(Writer& a_writer) override { Capture::WriteFiles(a_writer, std::exchange(files, {})); }

		private:
			Files files;
			bool reading = false;  // the GPU's words are on their way
		};

		/**
		 * @brief pipelines.csv, which names the shaders a GPU profile shows with the check of each fragment stage against its depth state, and
		 * stages.csv with the defines that compile each stage again: every one DCLF made this session. compat.txt when the monitor is on.
		 */
		class SessionReports final : public Contributor
		{
		public:
			void Begin(Context& a_context) override
			{
				if (Diagnostics::PlayerParity::Active())
					a_context.Note("compat.txt", "ok: " + Diagnostics::PlayerParity::WriteReport(a_context.Folder() / "compat.txt"));
				else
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

		/**
		 * @brief intel/isa/: the machine code of the lighting pipelines that the most objects use, for the Intel GPU capture. Intel's driver
		 * reports no internal representations, so each pipeline is built again for its cache data, which holds the code.
		 */
		class IntelCode final : public Contributor
		{
		public:
			std::string Unavailable() const override
			{
				if (!::Diagnostics::Sections::Intel::Active())
					return "skipped: the Intel GPU capture setting is off";
				return Installed() ? std::string{} : "DCLF is not installed";
			}
			void Begin(Context&) override
			{
				request.reset();
				objects.clear();
			}
			bool Poll(Context& a_context) override
			{
				// The compiler's load would slow the GPU the counters measure: they share a power budget on integrated graphics.
				if (!request && !::Diagnostics::Sections::Intel::Measuring())
					Request();
				if (request && request->Done())
					return true;
				if (!a_context.LastPoll())
					return false;
				a_context.Note("intel/isa", "failed: the pipelines were not built again in time");
				request.reset();
				return true;
			}
			void Cancel() override { request.reset(); }
			bool Armed() const override { return request != nullptr; }
			void Write(Writer& a_writer) override
			{
				if (!request)
					return;
				std::string index = "file,objects,pipeline\n";
				std::size_t files = 0;
				for (std::size_t i = 0; i < request->items.size(); ++i)
					for (const auto& code : request->items[i].codes) {
						const std::string file = fmt::format("{:02}.bin", files++);
						a_writer.Binary("intel/isa/" + file, { reinterpret_cast<const char*>(code.data.data()), code.data.size() }, "intel/isa");
						index += fmt::format("{},{},\"{}\"\n", file, objects[i], code.name);
					}
				a_writer.Text("intel/isa/index.csv", std::move(index), "intel/isa");
				if (!files)
					a_writer.Note("intel/isa", "failed: no pipeline gave its code");
				request.reset();
			}

		private:
			static constexpr std::size_t kPipelines = 4;

			void Request()
			{
				std::vector<PipelineCodeRequest::Item> items;
				if (const auto tables = Scene::FrameView::Get().AcceptedTables()) {
					std::vector<std::pair<std::uint32_t, std::uint32_t>> uses(tables->pipelines.size());  // objects, pipeline
					for (std::uint32_t p = 0; p < uses.size(); ++p)
						uses[p].second = p;
					for (const auto& object : tables->objects)
						if (object.pipelineIndex < uses.size())
							++uses[object.pipelineIndex].first;
					std::ranges::sort(uses, std::greater{});
					for (const auto& [count, pipeline] : uses) {
						if (!count || items.size() == kPipelines)
							break;
						if (KeyFamily(tables->pipelines[pipeline].rasterFlags) != Api::ProgramFamily::Count)
							continue;  // an effect, not a lighting shader
						items.push_back({ tables->pipelines[pipeline], {} });
						objects.push_back(count);
					}
				}
				request = std::make_shared<PipelineCodeRequest>(std::move(items));
				DrawPipelines::Get().RequestCode(request);
			}

			std::shared_ptr<PipelineCodeRequest> request;
			std::vector<std::uint32_t> objects;  // per item, how many use its pipeline
		};

		// ---- The shared files. ----

		std::string ToggleText(const ToggleSet& a_set)
		{
			std::string text = fmt::format("cull {}, pipeline {}, interiors {}, exteriors {}, cpu record {}", a_set.cullMode, PipelineName(a_set.pipeline),
				Draws::CpuPipelineForCell(a_set, true) ? "cpu" : "gpu", Draws::CpuPipelineForCell(a_set, false) ? "cpu" : "gpu", a_set.cpuRecord);
			for (const auto& toggle : ToggleTable())
				text += fmt::format(", {} {}", toggle.name, ToggleValue(a_set, toggle) ? 1 : 0);
			return text;
		}

		/** @brief The draw path DCLF chose at its pipelines' setup (DrawPipelines::Impl::Initialize). */
		const char* DrawPath()
		{
			const auto& pipelines = DrawPipelines::Get();
			if (!pipelines.Enabled())
				return "not set up";
			return pipelines.DeviceGenerated() ? "device-generated commands with pipeline sets" :
			       pipelines.GpuDriven()       ? "plain counted indirect draws per pipeline bucket" :
			                                     "CPU-driven (no counted indirect draws)";
		}

		void FillEnvironment(json& a_json)
		{
			const auto dclf = Dclf();
			if (a_json["device"].is_object())
				a_json["device"]["dclfDrawPath"] = DrawPath();
			a_json["dclf"] = { { "installed", dclf.installed }, { "unavailableReason", dclf.unavailableReason } };
			a_json["switches"] = SwitchSummary();
			a_json["reducedFeatures"] = ReducedFeatures();
			a_json["reportInterval"] = Reports::Interval();
			const auto& o = Diagnostics::Observe();
			const std::pair<const char*, bool> observers[] = { { "CS_DCLF_PARITY", o.parity }, { "CS_DCLF_STATS", o.stats }, { "CS_DCLF_PASS_STATS", o.passStats },
				{ "CS_DCLF_PROFILE", o.profile }, { "CS_DCLF_RELEASE_GUARD", o.releaseGuard } };
			json set = json::array();
			for (const auto& [name, on] : observers)
				if (on)
					set.push_back(name);
			a_json["observers"] = std::move(set);
			if (AnyObserverSwitch())
				a_json["warning"] = "developer switches are set; several make the normal path slower";
			a_json["compatibilityMonitor"] = Diagnostics::PlayerParity::Active();
			if (!dclf.installed)
				return;
			a_json["toggles"] = { { "requested", ToggleText(Toggles::Get().Requested()) }, { "active", ToggleText(ActiveToggles()) } };
			const auto& conditions = Draws::AttachedGraphConditions();
			a_json["graph"] = { { "cpuPipeline", conditions.cpuPipeline }, { "interior", conditions.interior },
				{ "cpuForced", Draws::GpuPipelineSupported() == Draws::GpuPipelineSupport::None } };
			a_json["frame"] = Scene::FrameView::Get().SceneStep();
		}

		void RegisterColumns()
		{
			using Capture::Row;
			// DCLF's render-thread time in the last finished frame, the frames since the last scene pass ended, and the epochs skipped so far in the
			// report window.
			Capture::RegisterFrameColumns({ 10, { "dclf_render_thread_us", "scene_lag_frames", "epochs_not_ready" }, [](Row& a_row) {
											   const bool on = Installed();
											   const auto step = on ? Scene::FrameView::Get().SceneStep() : 0u, done = on ? IndirectDraws::Get().ScenePassDoneFrame() : 0u;
											   a_row.Whole(on ? static_cast<std::uint32_t>(RenderThreadBudget::Get().LastFrame().totalUs) : 0u);
											   a_row.Whole(step > done ? step - done : 0u);
											   a_row.Whole(on ? IndirectDraws::Get().GetStats().notReady : 0u);
										   } });
			Capture::RegisterFrameColumns({ 30, { "loading", "running", "cpu_pipeline", "interior" }, [](Row& a_row) {
											   const bool on = Installed();
											   const auto conditions = on ? Draws::AttachedGraphConditions() : Draws::GraphConditions{};
											   a_row.Flag(on && Scene::FrameView::IsLoadingScreenUp());
											   a_row.Flag(on);
											   a_row.Flag(on && conditions.cpuPipeline);
											   a_row.Flag(on && conditions.interior);
										   } });
		}
	}

	void Install()
	{
		namespace Sections = ::Diagnostics::Sections;
		Sections::SetScene({ .step = [] { return Installed() ? std::optional(Scene::FrameView::Get().SceneStep()) : std::nullopt; }, .draws = &Runs });
		Sections::AddToEnvironment(&FillEnvironment);
		Sections::AddToFeatures([](json& a_json) { a_json["dclfIntegrations"] = Integrations::StatusLines(); });
		Capture::SetThread(Capture::Thread::SceneLane, &PostToSceneLane);
		Diagnostics::Subscribe<Diagnostics::ScenePoint::SceneLaneWork>(
			[](const Diagnostics::On<Diagnostics::ScenePoint::SceneLaneWork>&) { LaneJobs().Drain([](LaneJob a_job) { a_job(); }); });
		PoseCapture::Install();
		RegisterColumns();

		// The surface pictures of screen/ are read against the poses of the anchor frame.
		Capture::Register({ .name = "poses/poses.bin", .stage = Stage::AsPlayed }, std::make_unique<Poses>());
		// It reaches back before the capture's start.
		Capture::RegisterRing({ .name = "cull/" }, [](const Capture::Keys& a_start, const Capture::Keys& a_end) {
			Files files;
			AddFiles(files, "cull/", Diagnostics::CullHistory::Files(a_start.frame, a_end.frame));
			return files;
		});

		// The mesh check adds the object picture to the anchor frame, which frame/contents takes before these begin.
		Diagnostics::MeshCapture::Install(&Runs);
		Capture::Register({ .name = "screen/", .stage = Stage::Contents, .order = 0 }, std::make_unique<ScreenBuffers>());
		Capture::Register({ .name = "mesh/", .stage = Stage::Contents, .perturbs = Perturbs::Yes, .deadline = 60s, .order = 10 }, std::make_unique<Meshes>());
		Capture::Register({ .name = "pass-stats.csv", .stage = Stage::Contents, .perturbs = Perturbs::Yes, .order = 20 }, std::make_unique<PassStatistics>());

		Capture::Register({ .name = "reports", .order = -100 }, std::make_unique<ReportWindow>());
		Capture::Register({ .name = "telemetry", .order = -90 }, std::make_unique<Telemetry>());
		Capture::Register({ .name = "scene" }, std::make_unique<SceneState>());
		Capture::Register({ .name = "water/" }, std::make_unique<Water>());
		Capture::Register({ .name = "portals.txt" }, std::make_unique<PortalDump>());
		Capture::Register({ .name = "portals/" }, std::make_unique<PortalRows>());
		Capture::Register({ .name = "shadows", .perturbs = Perturbs::Yes }, std::make_unique<Shadows>());
		// After the counters' section, whose measurement it waits for.
		Capture::Register({ .name = "intel/isa", .stage = Stage::Finish, .deadline = std::chrono::minutes(4), .order = 10 }, std::make_unique<IntelCode>());
		Capture::Register({ .name = "pipelines, compatibility", .stage = Stage::Finish }, std::make_unique<SessionReports>());
	}
}
