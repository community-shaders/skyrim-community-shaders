// The diagnostic capture's state machine. The render thread owns the session, the scene lane writes its sections at a pass's end,
// and Bundle.cpp's worker writes the rest and zips it.

#include "CaptureInternal.h"
#include "PoseCapture.h"
#include "RadeonPanel.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/MotionTrace.h"

#include "Features/DrawcallLimitFix.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/CullHistory.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCapture.h"
#include "SceneRenderer/Observe/Observation.h"
#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "Features/DrawcallLimitFix/Diagnostics/Reports/FrameSummary.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/FrameAudit.h"
#include "Features/DrawcallLimitFix/Diagnostics/TelemetryProfile.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeCensus.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterShapes.h"
#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterTrace.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"

#include "DxvkLoader.h"
#include "Feature.h"
#include "Features/CameraLatencyFix.h"
#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/MenuIcons.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Scaleform/UiTrace.h"
#include "State.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/FileSystem.h"
#include "Utils/FrameTiming.h"
#include "Utils/LogTee.h"
#include "Utils/Notifications.h"
#include "Utils/UI.h"
#include "Vram/DxvkMemory.h"
#include <BasicTelemetry/ProcessMemory.h>
#include "Vram/VramLedger.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <algorithm>
#include <ctime>
#include <iterator>
#include <optional>
#include <thread>
#include <utility>

namespace DCLF::Capture
{
	namespace
	{
		constexpr auto kMenuClosedDelay = std::chrono::seconds(2);
		constexpr auto kFinishTimeout = std::chrono::seconds(3);
		constexpr auto kVramTimeout = std::chrono::seconds(2);  // DXVK's snapshot normally comes a frame or two after the request
		constexpr std::uint32_t kVramSampleFrames = 10;
		constexpr std::size_t kMaxFrames = 8192;
		constexpr std::size_t kMaxEpochs = std::size_t(1) << 17;
		// How long a capture waits for the GPU's first frame timed per pass. Past it the window starts without, and says so.
		constexpr auto kPrimingTimeout = std::chrono::seconds(10);
		// The UI trace (ui/) records the UI draws of the window's first presents: a repeated render's replay is among them.
		constexpr std::uint32_t kUiTracePresents = 3;

		std::atomic<Phase> phase{ Phase::Idle };
		std::atomic<float> progress{ 0.0f };
		std::mutex statusMutex;
		std::filesystem::path lastResult;
		std::string lastError;
		std::atomic<bool> packagingDone{ false };

		// Render thread only.
		std::shared_ptr<Session> session;
		std::uint32_t nextId = 1;
		float armedSeconds = 10.0f;
		bool armedImmediate = false;
		std::optional<std::chrono::steady_clock::time_point> menuClosedSince;
		LARGE_INTEGER lastPresent{};
		std::uint32_t presentCount = 0;
		int menuSeconds = 10;

		struct LaneRequest
		{
			std::weak_ptr<Session> session;
			std::string label;
		};
		std::mutex laneMutex;
		std::vector<LaneRequest> laneRequests;
		std::atomic<bool> laneWanted{ false };

		DrawcallLimitFix::CaptureInfo Dclf() { return globals::features::drawcallLimitFix.GetCaptureInfo(); }

		/** @brief State::frameCount, the frame number the render graph files its epochs under. */
		std::uint64_t RenderFrame() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		std::string Stamp(std::chrono::system_clock::time_point a_time)
		{
			const auto t = std::chrono::system_clock::to_time_t(a_time);
			std::tm local{};
			localtime_s(&local, &t);
			char text[32]{};
			std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
			return text;
		}

		void WriteText(Session& a_session, const std::filesystem::path& a_path, std::string_view a_text, std::string_view a_section)
		{
			const bool written = Util::FileHelpers::WriteFileAtomically(a_path, a_text, "DCLF capture");
			a_session.Note(std::string(a_section), written ? "ok" : "failed: could not write the file");
		}

		/** @brief Whether late look runs this session (native, Camera Latency Fix loaded): its sections are written. */
		bool LateLookRuns() { return globals::features::cameraLatencyFix.loaded && CameraLatency::InputTap::Installed(); }

		/**
		 * @brief late-look.txt under a_label: late look's settings, counters and last look state; at the end also the hook scan, the
		 * renders', look applications' and snapshots' rows over the window (late-look/), and its counters in capture.log. Render thread.
		 */
		void WriteLateLook(Session& a_session, std::string_view a_label, bool a_end)
		{
			const auto name = fmt::format("{}/late-look.txt", a_label);
			if (!LateLookRuns()) {
				a_session.Note(name, "skipped: late look is not installed (Camera Latency Fix off, or not the native renderer)");
				return;
			}
			if (!a_end) {
				CameraLatency::LateLook::BeginTrace();
				WriteText(a_session, a_session.dir / a_label / "late-look.txt", CameraLatency::LateLook::Report(false), name);
				return;
			}
			CameraLatency::LateLook::LogStatsNow();
			const auto trace = CameraLatency::LateLook::EndTrace();
			WriteText(a_session, a_session.dir / a_label / "late-look.txt", CameraLatency::LateLook::Report(true), name);
			const auto note = [](std::uint64_t a_dropped) { return a_dropped ? fmt::format("ok, {} rows past capacity left out", a_dropped) : std::string("ok"); };
			const bool renders = Util::FileHelpers::WriteFileAtomically(a_session.dir / "late-look" / "renders.csv", trace.renders, "DCLF capture");
			a_session.Note("late-look/renders.csv", renders ? note(trace.rendersDropped) : "failed: could not write the file");
			const bool applies = Util::FileHelpers::WriteFileAtomically(a_session.dir / "late-look" / "applies.csv", trace.applies, "DCLF capture");
			a_session.Note("late-look/applies.csv", applies ? note(trace.appliesDropped) : "failed: could not write the file");
			const bool updates = Util::FileHelpers::WriteFileAtomically(a_session.dir / "late-look" / "updates.csv", trace.updates, "DCLF capture");
			a_session.Note("late-look/updates.csv", updates ? note(trace.updatesDropped) : "failed: could not write the file");
		}

		/** @brief motion/: each update's and each render's timing over the window, with both presentation clocks. Render thread. */
		void WriteMotion(Session& a_session)
		{
			if constexpr (!Snapshot::MotionTrace::kBuilt) {
				a_session.Note("motion", "skipped: this build leaves the motion record out");
				return;
			}
			const auto trace = Snapshot::MotionTrace::End();
			const auto write = [&](const char* a_name, const std::string& a_text, std::uint64_t a_dropped) {
				const auto name = fmt::format("motion/{}", a_name);
				const bool written = Util::FileHelpers::WriteFileAtomically(a_session.dir / "motion" / a_name, a_text, "DCLF capture");
				a_session.Note(name, !written ? "failed: could not write the file" : a_dropped ? fmt::format("ok, {} rows past capacity left out", a_dropped) : "ok");
			};
			write("updates.csv", trace.updates, trace.updatesDropped);
			write("renders.csv", trace.renders, trace.rendersDropped);
			write("firstperson.csv", trace.firstPerson, trace.firstPersonDropped);
		}

		/**
		 * @brief water/: what moves the water's surface (summary.txt first), and every tracked water shape with why one was not drawn
		 * (shapes.txt first). Render thread: the shapes wait for the GPU once.
		 */
		void WriteWater(Session& a_session)
		{
			auto files = Features::Water::Trace::End();
			if (!Dclf().installed) {
				Features::Water::Shapes::Cancel();
				a_session.Note("water/", "skipped: DCLF is not installed");
				return;
			}
			std::ranges::move(Features::Water::Shapes::End(), std::back_inserter(files));
			for (const auto& [name, text] : files)
				WriteText(a_session, a_session.dir / "water" / name, text, "water/" + name);
		}

		/** @brief Writes vram.json under the waiting label. a_stale: DXVK's snapshot did not come in time, so its rows are older. Render thread. */
		void WriteVram(Session& a_session, bool a_stale)
		{
			const auto label = std::exchange(a_session.vramLabel, {});
			const auto section = fmt::format("{}/vram", label);
			try {
				const auto written = Vram::WriteJson(a_session.dir / label, "vram.json");
				if (written.empty())
					a_session.Note(section, "failed: not written");
				else
					a_session.Note(section, a_stale ? "ok, but its D3D11 rows are from an older DXVK snapshot: the requested one did not complete in time" : "ok");
			} catch (const std::exception& e) {
				a_session.Note(section, fmt::format("failed: {}", e.what()));
			}
		}

		/**
		 * @brief Asks for vram.json under a_label. With DXVK it waits for a new DXVK snapshot (PollVram), since the last one may be
		 * from long before, or never taken. Without DXVK every part is read at once. Render thread.
		 */
		void RequestVram(Session& a_session, std::string_view a_label)
		{
			if (!a_session.vramLabel.empty())
				WriteVram(a_session, true);
			a_session.vramLabel = a_label;
			if (!Vram::DxvkAvailable()) {
				WriteVram(a_session, false);
				return;
			}
			a_session.vramSerial = Vram::DxvkSnapshotSerial();
			a_session.vramDeadline = std::chrono::steady_clock::now() + kVramTimeout;
			Vram::RequestDxvkSnapshot();
		}

		/** @brief Writes the waiting vram.json once DXVK's snapshot has come, or at its deadline. Render thread, every Present. */
		void PollVram(Session& a_session)
		{
			if (a_session.vramLabel.empty())
				return;
			if (Vram::DxvkSnapshotSerial() != a_session.vramSerial)
				WriteVram(a_session, false);
			else if (std::chrono::steady_clock::now() > a_session.vramDeadline)
				WriteVram(a_session, true);
		}

		/** @brief Writes the start or end snapshot.txt, and asks for vram.json, under a_label. Render thread. */
		void WriteRenderSnapshot(Session& a_session, std::string_view a_label)
		{
			const auto dir = a_session.dir / a_label;
			std::string text = fmt::format("DCLF capture {} snapshot, frame {}\n", a_label, Scene::FrameView::Get().SceneStep());
			const auto section = [&](std::string_view a_name, const std::vector<std::string>& a_lines) {
				text += fmt::format("\n[{}]\n", a_name);
				for (const auto& line : a_lines)
					text += line + '\n';
			};
			const auto dclf = Dclf();
			section("integrations", Integrations::StatusLines());
			if (dclf.installed) {
				section("this frame", Reports::FrameSummary());
				std::vector<std::string> executor;
				const auto stats = ::RenderGraph::Frame::SharedExecutor().GetStatistics();
				executor.push_back(fmt::format("jobs: accepted {}, completed {}, cancelled {}, rejected {}, failed {}", stats.accepted, stats.completed,
					stats.cancelled, stats.rejected, stats.failed));
				for (std::size_t d = 0; d < stats.queued.size(); ++d)
					executor.push_back(fmt::format("domain {}: queued {}, active {}, high water {}", d, stats.queued[d], stats.active[d], stats.highWater[d]));
				for (const auto& loop : ::RenderGraph::Frame::SharedExecutor().GetParallelForStatistics(false))
					executor.push_back(fmt::format("parallel for {}: {} calls, {} chunks ({} by helpers), {} blocked for {:.3f} ms in all (longest {:.3f} ms)", loop.name,
						loop.calls, loop.chunks, loop.helperChunks, loop.blocked, loop.blockedNanoseconds / 1e6, loop.maxBlockedNanoseconds / 1e6));
				section("scene executor (cumulative since start)", executor);
				auto growth = Fades::RenderGrowthLines();
				for (auto& line : Integrations::AdvancedSkin::GrowthLines())
					growth.push_back(std::move(line));
				section("render-thread growth", growth);
				const auto skins = SkinPartitionWatch::GetCounts();
				section("skin partition watch (RaceMenu's morph copies)",
					{ fmt::format("copies since start {} (watches ended by a capture of the copy {}, by its free {}), watched now {}", skins.copies, skins.captured,
						skins.freed, skins.watched) });
			} else
				text += "\nDCLF is not installed: no frame state.\n";
			WriteText(a_session, dir / "snapshot.txt", text, fmt::format("{}/snapshot.txt", a_label));
			// What the frame draws with, from CS's own copies: broken transforms, exploded skins, texture bindings that disagree with their imports.
			if (dclf.installed)
				WriteText(a_session, dir / "drawn-audit.txt", Diagnostics::AuditDrawnValues(), fmt::format("{}/drawn-audit.txt", a_label));
			try {
				WriteText(a_session, dir / "memory.json", MemoryJson(a_session.luidLow, a_session.luidHigh), fmt::format("{}/memory.json", a_label));
			} catch (const std::exception& e) {
				a_session.Note(fmt::format("{}/memory.json", a_label), fmt::format("failed: {}", e.what()));
			}
			RequestVram(a_session, a_label);
			// The holder table, counted on each side over the next frames; the file lands beside memory.json before the bundle is zipped.
			Snapshot::Holders::RequestCensus(dir / "holders.json");
		}

		/** @brief Writes ui/ from the UI trace and notes each file. Render thread. */
		void WriteUiTrace(Session& a_session)
		{
			if (!a_session.ui)
				return;
			a_session.ui = false;
			try {
				for (auto& [name, state] : ::RenderGraph::Engine::Scaleform::UiTrace::Write(a_session.dir / "ui"))
					a_session.Note(std::move(name), std::move(state));
			} catch (const std::exception& e) {
				a_session.Note("ui", fmt::format("failed: {}", e.what()));
			}
		}

		/** @brief Walks the address space for a_label's address-space.csv on a worker: a walk of every region takes too long for Present. Render thread. */
		void WalkAddressSpace(const std::shared_ptr<Session>& a_session, std::string a_label)
		{
			a_session->jobsAsked.fetch_add(1, std::memory_order_acq_rel);
			auto section = a_label + "/address-space.csv";
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "DCLF capture address space", [a_session, a_label, section] {
				try {
					WriteText(*a_session, a_session->dir / a_label / "address-space.csv", AddressSpaceCsv(), section);
				} catch (const std::exception& e) {
					a_session->Note(section, fmt::format("failed: {}", e.what()));
				}
				a_session->jobsDone.fetch_add(1, std::memory_order_acq_rel);
			});
			if (!posted) {
				a_session->Note(section, "failed: the scheduler refused the walk");
				a_session->jobsDone.fetch_add(1, std::memory_order_acq_rel);
			}
		}

		/** @brief texture-streaming.json and texture-streaming.tsv under a_label: the controller's figures and every streamed texture. Render thread. */
		void AskStreaming(const std::shared_ptr<Session>& a_session, std::string a_label)
		{
			auto section = a_label + "/texture-streaming";
			a_session->jobsAsked.fetch_add(1, std::memory_order_acq_rel);
			const auto directory = a_session->dir / a_label;
			const bool asked = TextureStreaming::RequestDump(directory / "texture-streaming.tsv", [a_session, directory, section](std::size_t) {
				try {
					WriteText(*a_session, directory / "texture-streaming.json", StreamingJson(), section);
				} catch (const std::exception& e) {
					a_session->Note(section, fmt::format("failed: {}", e.what()));
				}
				a_session->jobsDone.fetch_add(1, std::memory_order_acq_rel);
			});
			if (!asked) {
				a_session->Note(section, "skipped: no texture is streamed this session");
				a_session->jobsDone.fetch_add(1, std::memory_order_acq_rel);
			}
		}

		/** @brief Reads the GPU's clocks on a worker: the driver can take a millisecond to answer. Render thread. */
		void ReadClocks(const std::shared_ptr<Session>& a_session)
		{
			if (a_session->clocksReading.exchange(true, std::memory_order_acq_rel))
				return;
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "DCLF capture GPU clocks", [a_session] {
				const auto clocks = basic_telemetry::process_memory::ReadGpuClocks(a_session->luidLow, a_session->luidHigh);
				{
					std::lock_guard lock(a_session->clocksMutex);
					a_session->clocks = clocks;
				}
				a_session->clocksReading.store(false, std::memory_order_release);
			});
			if (!posted)
				a_session->clocksReading.store(false, std::memory_order_release);
		}

		constexpr std::array kTimedThreads{ FrameTiming::Thread::Main, FrameTiming::Thread::Render, FrameTiming::Thread::Submit };

		/** @brief The render thread's wait and the threads' CPU times since the last call. Render thread. */
		void SampleThreads(Session& a_session, FrameSample& a_sample)
		{
			const double wait = FrameTiming::TotalWaitMs();
			a_sample.renderWaitMs = static_cast<float>(wait - std::exchange(a_session.lastWaitMs, wait));
			for (std::size_t i = 0; i < kTimedThreads.size(); ++i) {
				const double cpu = FrameTiming::ThreadCpuMs(kTimedThreads[i]);
				a_sample.threadCpuMs[i] = static_cast<float>((std::max)(0.0, cpu - std::exchange(a_session.lastThreadCpuMs[i], cpu)));
			}
		}

		/** @brief Asks the scene lane for its census sections under a_label. Render thread. */
		void AskLane(const std::shared_ptr<Session>& a_session, std::string a_label)
		{
			const auto dclf = Dclf();
			if (!dclf.installed || !dclf.unavailableReason.empty()) {
				a_session->Note(fmt::format("{}/scene", a_label), "skipped: DCLF is not running its scene work this session");
				return;
			}
			{
				std::lock_guard lock(laneMutex);
				laneRequests.push_back({ a_session, a_label });
			}
			a_session->laneAsked.fetch_add(1, std::memory_order_acq_rel);
			laneWanted.store(true, std::memory_order_release);
			WakeScenePass(SceneWake::FrameInput);
		}

		std::string ToggleText(const ToggleSet& a_set)
		{
			std::string text = fmt::format("cull {}, pipeline {}, interiors {}, exteriors {}, cpu record {}", a_set.cullMode, PipelineName(a_set.pipeline),
				Draws::CpuPipelineForCell(a_set, true) ? "cpu" : "gpu", Draws::CpuPipelineForCell(a_set, false) ? "cpu" : "gpu", a_set.cpuRecord);
			for (const auto& toggle : ToggleTable())
				text += fmt::format(", {} {}", toggle.name, ToggleValue(a_set, toggle) ? 1 : 0);
			return text;
		}

		/** @brief The environment.json section. Render thread. */
		std::string BuildEnvironment()
		{
			const auto dclf = Dclf();
			json j;
			j["cs"] = { { "version", Plugin::VERSION.string() }, { "build", std::string(Plugin::BUILD_DESCRIBE) }, { "label", Util::GetBuildLabel() } };
			j["game"] = { { "runtime", std::string(magic_enum::enum_name(REL::Module::GetRuntime())) }, { "version", REL::Module::get().version().string() } };
			j["gpu"] = globals::state ? globals::state->adapterDescription : std::string{};
			try {
				j["device"] = DeviceJson();
			} catch (const std::exception& e) {
				j["device"] = fmt::format("failed: {}", e.what());
			}
			j["dxvk"] = { { "loaded", DxvkLoader::IsLoaded() }, { "nativeRequested", DxvkLoader::NativeModeRequested() } };
			j["dclf"] = { { "installed", dclf.installed }, { "unavailableReason", dclf.unavailableReason } };
			j["switches"] = SwitchSummary();
			j["reducedFeatures"] = ReducedFeatures();
			j["reportInterval"] = Reports::Interval();
			const auto& o = Diagnostics::Observe();
			const std::pair<const char*, bool> observers[] = { { "CS_DCLF_PARITY", o.parity },
				{ "CS_DCLF_STATS", o.stats }, { "CS_DCLF_PASS_STATS", o.passStats }, { "CS_DCLF_PROFILE", o.profile },
				{ "CS_DCLF_RELEASE_GUARD", o.releaseGuard } };
			json set = json::array();
			for (const auto& [name, on] : observers)
				if (on)
					set.push_back(name);
			j["observers"] = set;
			if (AnyObserverSwitch())
				j["warning"] = "developer switches are set; several make the normal path slower";
			j["compatibilityMonitor"] = Diagnostics::PlayerParity::Active();
			if (dclf.installed) {
				j["toggles"] = { { "requested", ToggleText(Toggles::Get().Requested()) }, { "active", ToggleText(ActiveToggles()) } };
				const auto& conditions = Draws::AttachedGraphConditions();
				j["graph"] = { { "cpuPipeline", conditions.cpuPipeline }, { "interior", conditions.interior }, { "cpuForced", Draws::GpuPipelineSupported() == Draws::GpuPipelineSupport::None } };
				j["frame"] = Scene::FrameView::Get().SceneStep();
			}
			FILETIME created{}, exited{}, kernel{}, user{};
			if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
				FILETIME now{};
				GetSystemTimeAsFileTime(&now);
				const auto ticks = [](FILETIME a_time) { return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime; };
				j["uptimeSeconds"] = (ticks(now) - ticks(created)) / 10'000'000ull;
				j["cpuSeconds"] = { { "user", ticks(user) / 1e7 }, { "kernel", ticks(kernel) / 1e7 } };
			}
			return j.dump(1);
		}

		/** @brief Every feature, loaded or not, for features.json. Render thread. */
		std::string BuildFeatures()
		{
			json list = json::array();
			for (auto* feature : Feature::GetFeatureList()) {
				if (!feature)
					continue;
				const auto shortName = feature->GetShortName();
				list.push_back({ { "name", feature->GetName() }, { "shortName", shortName }, { "loaded", feature->loaded }, { "version", feature->version },
					{ "core", feature->IsCore() }, { "disabled", globals::state && globals::state->IsFeatureDisabled(shortName) } });
			}
			json j;
			j["features"] = std::move(list);
			j["dclfIntegrations"] = Integrations::StatusLines();
			return j.dump(1);
		}

		/** @brief The load order and the player's place. Main thread, in an SKSE task. */
		MainThreadInfo ReadMainThread()
		{
			MainThreadInfo info;
			if (auto* data = CS_ENGINE_READ(Data, CapturePoint, RE::TESDataHandler::GetSingleton())) {
				const auto list = [&](RE::TESFile** a_files, std::uint32_t a_count, std::string_view a_kind) {
					for (std::uint32_t i = 0; a_files && i < a_count; ++i)
						if (a_files[i])
							info.loadOrder += fmt::format("{} {:3} {}\n", a_kind, i, a_files[i]->fileName);
				};
				list(data->GetLoadedMods(), data->GetLoadedModCount(), "full ");
				list(data->GetLoadedLightMods(), data->GetLoadedLightModCount(), "light");
			}
			json j = json::object();
			if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton())) {
				const auto& position = player->GetPosition();
				j["position"] = { position.x, position.y, position.z };
				if (auto* cell = player->GetParentCell()) {
					info.cell = cell->GetFormID();
					j["cell"] = { { "formId", fmt::format("{:08X}", cell->GetFormID()) }, { "editorId", cell->GetFormEditorID() ? cell->GetFormEditorID() : "" },
						{ "interior", cell->IsInteriorCell() } };
				}
				if (auto* world = player->GetWorldspace())
					j["worldspace"] = { { "formId", fmt::format("{:08X}", world->GetFormID()) }, { "editorId", world->GetFormEditorID() ? world->GetFormEditorID() : "" } };
			}
			info.location = j.dump(1);
			return info;
		}

		/** @brief Once a capture. Render thread. */
		void AskScreenshot(Session& a_session)
		{
			if (!std::exchange(a_session.screenshotAsked, true))
				globals::features::screenshotFeature.RequestCapture(a_session.dir / "screenshot.png");
		}

		/** @brief Starts the mesh/ folder. Ahead of the window, so that its frames are timed without the picture's passes. Render thread. */
		void StartMeshes(Session& a_session)
		{
			const auto dclf = Dclf();
			if (RenderGraphRuntime::Get().IsActive() && dclf.installed && dclf.unavailableReason.empty())
				Diagnostics::MeshCapture::Begin(a_session.dir / "mesh");
			else
				a_session.Note("mesh/", "skipped: DCLF is not running its scene work on the render graph this session");
		}

		/** @brief Times every pass of the render graph from now on. The window starts once an epoch timed that way has completed. Render thread. */
		void StartTiming(Session& a_session)
		{
			RenderGraphRuntime::Get().BeginCaptureTiming();
			a_session.gpuTiming = true;
			a_session.primingDeadline = std::chrono::steady_clock::now() + kPrimingTimeout;
			logger::info("[DCLF] capture {}: waiting for the GPU's first frame timed per pass", a_session.id);
		}

		/** @brief poses/: every nearby character's skeleton, skins and poses until the window's end (PoseCapture.h). Render thread. */
		void StartPoses(Session& a_session)
		{
			if (auto refused = PoseCapture::Begin(a_session.dir / "poses"); !refused.empty())
				a_session.Note("poses/poses.bin", std::move(refused));
		}

		/**
		 * @brief Starts the window: flushes the reports, writes the start sections and asks for the screenshot. The GPU's passes
		 * are timed by now when the graph runs. Render thread.
		 */
		void StartWindow(const std::shared_ptr<Session>& a_session)
		{
			auto& s = *a_session;
			const auto dclf = Dclf();
			s.start = std::chrono::steady_clock::now();
			s.startFrame = dclf.installed ? Scene::FrameView::Get().SceneStep() : presentCount;
			s.startRenderFrame = RenderFrame();
			logger::info("[DCLF] capture {}: started for {:.0f} s at frame {}; the next report window is the one before the capture", s.id, s.seconds, s.startFrame);
			Reports::captureStatistics.store(true, std::memory_order_relaxed);
			Reports::Flush();
			Diagnostics::TelemetryPhase("capture", s.dir / "telemetry");
			Snapshot::MotionTrace::Begin();
			if (!PoseCapture::Recording())
				StartPoses(s);
			Features::Water::Trace::Begin();
			Features::Water::Shapes::Begin();
			WriteRenderSnapshot(s, "start");
			WriteLateLook(s, "start", false);
			WalkAddressSpace(a_session, "start");
			AskStreaming(a_session, "start");
			AskLane(a_session, "start");
			AskScreenshot(s);
			// portals.txt: one portal dump, at the window's first walk of a portal graph with rooms.
			Features::Portals::CaptureDump::Request(s.id);
			// portals/: the walks, drawn views, shadow lights and graph, a row per frame of the window.
			Features::Portals::History::Begin(s.id);
			// The shadows section: the sun trace's rows for the window and, once the screenshot is taken, its shot set (three shots of
			// the shadow mask that show both sun cascades' maps and name a caster flattened across one; the lighting is wrong on the
			// renders they take). Native only, where the world masks are CS's.
			if (dclf.installed && ::RenderGraph::Engine::Native::Active()) {
				Features::ShadowMask::BeginSunTrace(s.dir / "shadows");
				s.shadows = true;
			} else
				s.Note("shadows", "skipped: native modes only (the sun trace runs from native's world masks)");
			// The ui section: every UI draw of the first presents, what its textures resolved to, and dumps of them. Native only,
			// where the UI is CS's replay.
			if (::RenderGraph::Engine::Native::Active()) {
				::RenderGraph::Engine::Scaleform::UiTrace::Begin(kUiTracePresents);
				s.ui = true;
			} else
				s.Note("ui", "skipped: native modes only (the UI trace follows native's UI replay)");
			s.frames.reserve(kMaxFrames);
			FrameSample threadsStart;
			SampleThreads(s, threadsStart);
			QueryPerformanceCounter(&lastPresent);
			progress = 0.0f;
			// The AMD GPU capture's start marker or profile timer.
			Radeon::OnWindowStart(a_session);
			phase = Phase::Recording;
		}

		/**
		 * @brief Makes the session and its folder, and turns on what the window needs ahead of it: per-pass GPU timestamps and the
		 * main passes' pipeline statistics. Both re-record the graph's kept recordings, so the window starts once an epoch timed
		 * that way has completed (Priming). Without the graph it starts at once. Render thread.
		 */
		void Start()
		{
			const auto dclf = Dclf();
			auto s = std::make_shared<Session>();
			s->id = nextId++;
			s->seconds = armedSeconds;
			s->fromMenu = !armedImmediate;
			s->startWall = std::chrono::system_clock::now();
			s->start = std::chrono::steady_clock::now();
			s->startFrame = dclf.installed ? Scene::FrameView::Get().SceneStep() : presentCount;
			const auto logDir = logger::log_directory();
			if (!logDir) {
				std::lock_guard lock(statusMutex);
				lastError = "no log directory";
				phase = Phase::Idle;
				return;
			}
			s->dir = *logDir / ("DCLF-Capture-" + Stamp(s->startWall));
			std::error_code error;
			for (const auto* sub : { "start", "end", "telemetry", "logs", "shadows", "late-look", "motion", "poses", "water", "mesh" })
				std::filesystem::create_directories(s->dir / sub, error);
			if (error) {
				std::lock_guard lock(statusMutex);
				lastError = fmt::format("could not create {}: {}", s->dir.string(), error.message());
				phase = Phase::Idle;
				return;
			}
			// The tee first, so the flushed window leading up to the click is in the bundle too.
			try {
				auto tee = std::make_shared<spdlog::sinks::basic_file_sink_mt>((s->dir / "capture.log").string(), true);
				tee->set_pattern(Util::LogTee::kPattern);
				Util::LogTee::AddSink(tee);
				s->tee = std::move(tee);
			} catch (const std::exception& e) {
				s->Note("capture.log", fmt::format("failed: {}", e.what()));
			}
			// The kernel's memory figures are read for the game's adapter.
			if (!D3D11AdapterLuid(s->luidLow, s->luidHigh)) {
				s->luidLow = 0;
				s->luidHigh = 0;
			}
			if (dclf.installed && dclf.unavailableReason.empty()) {
				PassStatsCapture::active.store(true, std::memory_order_relaxed);
				s->passStats = true;
			} else
				s->Note("pass-stats.csv", "skipped: DCLF is not running its scene work this session");
			session = s;
			ReadClocks(s);
			if (RenderGraphRuntime::Get().IsActive()) {
				// The screen buffers first, and the screenshot with them: the timings' switch records every pass again, which cures
				// a pass that kept an old size. The meshes follow: their picture's passes are a build of their own.
				if (const auto refused = Screen::Begin(); refused.empty()) {
					s->screenPending = true;
					// The surface pictures are read against the poses of their frame.
					StartPoses(*s);
					AskScreenshot(*s);
					logger::info("[DCLF] capture {}: taking the screen buffers", s->id);
				} else {
					s->Note("screen/", "skipped: " + refused);
					StartMeshes(*s);
					StartTiming(*s);
				}
				phase = Phase::Priming;
				return;
			}
			StartMeshes(*s);
			s->Note("screen/", "skipped: there is no render graph, so no pass tells its sizes");
			if (const auto refused = GpuFrameTimer::Start(); !refused.empty()) {
				s->Note("gpu timing", "skipped: " + refused);
				StartWindow(s);
				return;
			}
			s->d3d11Timing = true;
			s->primingDeadline = std::chrono::steady_clock::now() + kPrimingTimeout;
			logger::info("[DCLF] capture {}: waiting for the GPU's first timed D3D11 frame", s->id);
			phase = Phase::Priming;
		}

		/** @brief Moves the D3D11 frames the GPU finished since the last call into the session, the window's only. Render thread. */
		void TakeD3D11Frames(Session& a_session)
		{
			if (!a_session.d3d11Timing)
				return;
			for (auto& frame : GpuFrameTimer::Take()) {
				a_session.lastD3D11Frame = std::max(a_session.lastD3D11Frame, frame.renderFrame);
				if (frame.renderFrame < a_session.startRenderFrame || (a_session.endRenderFrame && frame.renderFrame > a_session.endRenderFrame))
					continue;
				if (a_session.d3d11Frames.size() < kMaxFrames)
					a_session.d3d11Frames.push_back(std::move(frame));
			}
		}

		/** @brief Moves the epochs the graph timed since the last call into the session, the window's only. Render thread. */
		void TakeEpochs(Session& a_session)
		{
			if (!a_session.gpuTiming)
				return;
			for (auto& epoch : RenderGraphRuntime::Get().TakeCapturedEpochs()) {
				a_session.lastEpochRenderFrame = std::max(a_session.lastEpochRenderFrame, epoch.renderFrame);
				if (epoch.renderFrame < a_session.startRenderFrame || (a_session.endRenderFrame && epoch.renderFrame > a_session.endRenderFrame))
					continue;
				if (a_session.epochs.size() < kMaxEpochs)
					a_session.epochs.push_back(std::move(epoch));
				else
					++a_session.epochsDropped;
			}
		}

		void Sample(const std::shared_ptr<Session>& a_shared)
		{
			auto& a_session = *a_shared;
			static const double msPerTick = Reports::MsPerTick();
			LARGE_INTEGER now{};
			QueryPerformanceCounter(&now);
			FrameSample f;
			f.presentMs = static_cast<float>((now.QuadPart - lastPresent.QuadPart) * msPerTick);
			lastPresent = now;
			SampleThreads(a_session, f);
			const auto dclf = Dclf();
			f.running = dclf.installed;
			if (dclf.installed) {
				f.frame = Scene::FrameView::Get().SceneStep();
				f.loading = Scene::FrameView::IsLoadingScreenUp();
				const auto& conditions = Draws::AttachedGraphConditions();
				f.cpuPipeline = conditions.cpuPipeline;
				f.interior = conditions.interior;
				const auto done = IndirectDraws::Get().ScenePassDoneFrame();
				f.sceneLag = f.frame > done ? f.frame - done : 0u;
				f.notReady = IndirectDraws::Get().GetStats().notReady;
				f.dclfUs = static_cast<std::uint32_t>(RenderThreadBudget::Get().LastFrame().totalUs);
				const auto stats = ::RenderGraph::Frame::SharedExecutor().GetStatistics();
				for (std::size_t d = 0; d < f.queued.size() && d < stats.queued.size(); ++d)
					f.queued[d] = static_cast<std::uint32_t>(stats.queued[d]);
			} else
				f.frame = presentCount;
			f.renderFrame = RenderFrame();
			// The driver's and the kernel's figures cost calls into them: every 10th Present, carried between. The pass statistics too.
			if ((a_session.frames.size() + a_session.framesDropped) % kVramSampleFrames == 0) {
				a_session.vramMB = static_cast<std::uint32_t>(Vram::DeviceLocalUsage() >> 20);
				const auto gpu = basic_telemetry::process_memory::ReadGpu(a_session.luidLow, a_session.luidHigh);
				a_session.budgetMB = static_cast<std::uint32_t>(gpu.localBudget >> 20);
				a_session.nonLocalMB = static_cast<std::uint32_t>(gpu.nonLocalUsage >> 20);
				const auto process = basic_telemetry::process_memory::ReadProcess();
				a_session.privateMB = static_cast<std::uint32_t>(process.privateBytes >> 20);
				a_session.workingSetMB = static_cast<std::uint32_t>(process.workingSet >> 20);
				ReadClocks(a_shared);
				if (a_session.passStats) {
					const auto stats = PassStatsCapture::Read();
					if (stats.available) {
						a_session.passStatsSum.available = true;
						for (std::size_t kind = 0; kind < stats.sums.size(); ++kind) {
							for (std::size_t field = 0; field < stats.sums[kind].size(); ++field)
								a_session.passStatsSum.sums[kind][field] += stats.sums[kind][field];
							a_session.passStatsSum.runs[kind] += stats.runs[kind];
							a_session.passStatsSum.notRun[kind] += stats.notRun[kind];
						}
						// Counted since the session started, so the latest sample holds them.
						a_session.passStatsSum.recorded = stats.recorded;
						a_session.passStatsSum.rangesUsed = stats.rangesUsed;
						a_session.passStatsSum.rangesRefused = stats.rangesRefused;
						++a_session.passStatsSamples;
					}
				}
			}
			f.vramMB = a_session.vramMB;
			f.budgetMB = a_session.budgetMB;
			f.nonLocalMB = a_session.nonLocalMB;
			f.privateMB = a_session.privateMB;
			f.workingSetMB = a_session.workingSetMB;
			{
				std::lock_guard lock(a_session.clocksMutex);
				f.clocks = a_session.clocks;
			}
			if (a_session.frames.size() < a_session.frames.capacity())
				a_session.frames.push_back(f);
			else
				++a_session.framesDropped;
		}

		void EndWindow(const std::shared_ptr<Session>& a_session)
		{
			auto& s = *a_session;
			const auto dclf = Dclf();
			s.end = std::chrono::steady_clock::now();
			s.endFrame = dclf.installed ? Scene::FrameView::Get().SceneStep() : presentCount;
			s.endRenderFrame = std::max(RenderFrame(), s.startRenderFrame);
			// The statistics' last sample was the window's last tenth Present.
			PassStatsCapture::active.store(false, std::memory_order_relaxed);
			logger::info("[DCLF] capture {}: the window ended at frame {} after {} Presents; the next report window covers the capture", s.id, s.endFrame,
				s.frames.size() + s.framesDropped);
			Reports::Flush();
			WriteRenderSnapshot(s, "end");
			WriteLateLook(s, "end", true);
			WriteMotion(s);
			if (PoseCapture::Recording())
				s.Note("poses/poses.bin", PoseCapture::End());
			WriteWater(s);
			WalkAddressSpace(a_session, "end");
			AskStreaming(a_session, "end");
			WriteDriverFiles(s, s.dir / "end");
			AskLane(a_session, "end");
			Diagnostics::TelemetryPhase("off");
			// A portal dump no walk took by now is not taken. One taken waits for its roots in Finishing.
			Features::Portals::CaptureDump::EndWindow();
			Features::Portals::History::End();
			// The AMD GPU capture's end marker and memory trace dump.
			Radeon::OnWindowEnd(s);
			// A UI trace the window outlasted is written by now; one still recording is written with what it has.
			WriteUiTrace(s);
			if (s.shadows) {
				// The sun trace's rows end here. A shot of its set still in flight is waited for before packaging.
				Features::ShadowMask::EndSunTrace();
				s.Note("shadows/sun.csv", std::filesystem::exists(s.dir / "shadows" / "sun.csv") ? "ok" : "failed: not written");
				// The slot table the shots' object slots are read against, and the frame's rows and palettes against the engine now.
				s.Note("shadows/slots.txt", Diagnostics::WriteSlotTable(s.dir / "shadows" / "slots.txt") ? "ok" : "failed: could not write the file");
				WriteText(s, s.dir / "shadows" / "audit.txt", Diagnostics::AuditFrameRows() + '\n' + Diagnostics::AuditFramePalettes() + '\n', "shadows/audit.txt");
			}
			s.environment = BuildEnvironment();
			s.features = BuildFeatures();
			if (globals::state) {
				json settings;
				globals::state->SaveToJson(settings);
				s.settings = settings.dump(1);
			}
			if (Diagnostics::PlayerParity::Active()) {
				const auto result = Diagnostics::PlayerParity::WriteReport(s.dir / "compat.txt");
				s.Note("compat.txt", "ok: " + result);
			} else
				s.Note("compat.txt", Diagnostics::PlayerParity::kBuilt ? "skipped: the compatibility monitor is off" : "skipped: this build leaves the compatibility monitor out");
			// The load order and the player's place are the main thread's to read.
			auto promise = std::make_shared<std::promise<MainThreadInfo>>();
			s.mainThread = promise->get_future().share();
			if (auto* tasks = SKSE::GetTaskInterface())
				tasks->AddTask([promise] {
					try {
						promise->set_value(ReadMainThread());
					} catch (...) {
						promise->set_exception(std::current_exception());
					}
				});
			else
				promise->set_value({});
			s.finishDeadline = std::chrono::steady_clock::now() + kFinishTimeout;
			s.finishFrames = 0;
			phase = Phase::Finishing;
		}

		void DetachTee(Session& a_session)
		{
			if (!a_session.tee)
				return;
			Util::LogTee::RemoveSink(a_session.tee);
			a_session.tee->flush();
			a_session.tee.reset();
		}

		void Finish(std::shared_ptr<Session> a_session)
		{
			auto& s = *a_session;
			const auto asked = s.laneAsked.load(std::memory_order_acquire), done = s.laneDone.load(std::memory_order_acquire);
			if (done < asked)
				s.Note("scene", fmt::format("timed out: {} of {} scene sections written", done, asked));
			if (s.shadows)
				for (const auto* part : { "low", "mid", "high" }) {
					const auto name = fmt::format("shadows/mask-slots-{}.png", part);
					std::error_code ec;
					s.Note(name, std::filesystem::exists(s.dir / name, ec) ? "ok" : "failed: the shot was not taken in the window");
				}
			auto portals = Features::Portals::CaptureDump::Take(s.id);
			s.portals = std::move(portals.text);
			s.portalsAbsent = std::move(portals.absent);
			s.portalHistory = Features::Portals::History::Take();
			s.cullHistory = Diagnostics::CullHistory::Files(s.startFrame, s.endFrame);
			// The flushed reports have run on both threads, so statistics go quiet again. The window's epochs are in.
			Reports::captureStatistics.store(false, std::memory_order_relaxed);
			if (s.gpuTiming) {
				TakeEpochs(s);
				RenderGraphRuntime::Get().EndCaptureTiming();
				if (s.lastEpochRenderFrame < s.endRenderFrame)
					s.Note("gpu timing/last frames", fmt::format("timed out: the epochs of frames {} to {} had not completed", s.lastEpochRenderFrame + 1, s.endRenderFrame));
			}
			if (s.d3d11Timing) {
				TakeD3D11Frames(s);
				s.d3d11Missed = GpuFrameTimer::Missed();
				GpuFrameTimer::Stop();
				if (s.lastD3D11Frame < s.endRenderFrame)
					s.Note("gpu timing/last frames", fmt::format("timed out: the GPU times of frames {} to {} had not arrived", s.lastD3D11Frame + 1, s.endRenderFrame));
			}
			const auto jobsAsked = s.jobsAsked.load(std::memory_order_acquire), jobsDone = s.jobsDone.load(std::memory_order_acquire);
			if (jobsDone < jobsAsked)
				s.Note("address-space, texture-streaming", fmt::format("timed out: {} of {} written before packaging", jobsDone, jobsAsked));
			logger::info("[DCLF] capture {}: packaging {}", s.id, s.dir.string());
			DetachTee(s);
			phase = Phase::Packaging;
			// Packaging writes the capture's files: the blocking lane.
			const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "DCLF capture packaging", [a_session] {
				std::string error;
				std::filesystem::path result;
				try {
					result = Package(*a_session, error);
				} catch (const std::exception& e) {
					error = fmt::format("packaging failed: {}", e.what());
					result = a_session->dir;
				}
				{
					std::lock_guard lock(statusMutex);
					lastResult = result;
					lastError = error;
				}
				logger::info("[DCLF] capture {}: written to {}{}", a_session->id, result.string(), error.empty() ? "" : " (" + error + ")");
				packagingDone.store(true, std::memory_order_release);
				phase = Phase::Idle;
			});
			if (!posted) {
				logger::error("[DCLF] capture {}: the scheduler refused its packaging; the files stay in {}", s.id, s.dir.string());
				packagingDone.store(true, std::memory_order_release);
				phase = Phase::Idle;
			}
			session.reset();
		}
	}

	void Request(float a_seconds, bool a_immediate)
	{
		if (phase.load() != Phase::Idle)
			return;
		armedSeconds = std::clamp(a_seconds, 1.0f, 120.0f);
		armedImmediate = a_immediate;
		menuClosedSince.reset();
		{
			std::lock_guard lock(statusMutex);
			lastError.clear();
		}
		phase = Phase::Armed;
		logger::info("[DCLF] capture: armed for {:.0f} s{}", armedSeconds, a_immediate ? "" : "; it starts once the menu is closed");
	}

	void RequestNow()
	{
		if (phase.load() == Phase::Armed)
			armedImmediate = true;
		else
			Request(static_cast<float>(menuSeconds), true);
	}

	void Cancel()
	{
		const auto now = phase.load();
		if (now == Phase::Armed) {
			phase = Phase::Idle;
			return;
		}
		if ((now != Phase::Priming && now != Phase::Recording && now != Phase::Finishing) || !session)
			return;
		logger::info("[DCLF] capture {}: cancelled", session->id);
		Reports::captureStatistics.store(false, std::memory_order_relaxed);
		PassStatsCapture::active.store(false, std::memory_order_relaxed);
		Screen::Cancel();
		if (session->gpuTiming)
			RenderGraphRuntime::Get().EndCaptureTiming();
		if (session->d3d11Timing)
			GpuFrameTimer::Stop();
		if (now == Phase::Recording)
			Diagnostics::TelemetryPhase("off");
		if (session->shadows)
			Features::ShadowMask::EndSunTrace();
		::RenderGraph::Engine::Scaleform::UiTrace::Cancel();
		Features::Portals::CaptureDump::Cancel();
		Features::Portals::History::Cancel();
		(void)CameraLatency::LateLook::EndTrace();
		(void)Snapshot::MotionTrace::End();
		PoseCapture::Cancel();
		(void)Features::Water::Trace::End();
		Features::Water::Shapes::Cancel();
		Diagnostics::MeshCapture::Cancel();
		DetachTee(*session);
		std::error_code error;
		std::filesystem::remove_all(session->dir, error);
		session.reset();
		phase = Phase::Idle;
	}

	Status GetStatus()
	{
		Status status;
		status.phase = phase.load();
		status.progress = progress.load();
		std::lock_guard lock(statusMutex);
		status.lastResult = lastResult;
		status.lastError = lastError;
		return status;
	}

	bool Recording() { return phase.load(std::memory_order_relaxed) == Phase::Recording; }

	void OnPresent()
	{
		++presentCount;
		if (packagingDone.exchange(false, std::memory_order_acq_rel)) {
			const auto status = GetStatus();
			Util::Notifications::Show(fmt::format("{} {}", T("feature.dclf.capture.written", "DCLF capture written:"), status.lastResult.filename().string()),
				status.lastError.empty() ? Util::Colors::GetSuccess() : Util::Colors::GetWarning());
		}
		switch (phase.load(std::memory_order_relaxed)) {
		case Phase::Armed:
			{
				if (armedImmediate) {
					Start();
					break;
				}
				const auto now = std::chrono::steady_clock::now();
				if (globals::menu && globals::menu->IsOpen())
					menuClosedSince.reset();
				else if (!menuClosedSince)
					menuClosedSince = now;
				else if (now - *menuClosedSince >= kMenuClosedDelay)
					Start();
				break;
			}
		case Phase::Priming:
			{
				if (!session)
					break;
				if (session->d3d11Timing) {
					// The frames from before the window are not the capture's.
					if (!GpuFrameTimer::Take().empty()) {
						session->Note("gpu timing", "ok: D3D11 timestamps");
						StartWindow(session);
					} else if (std::chrono::steady_clock::now() > session->primingDeadline) {
						session->Note("gpu timing", fmt::format("failed: the GPU finished no timed frame within {} s of the request; the window started without one",
														kPrimingTimeout.count()));
						StartWindow(session);
					}
					break;
				}
				if (session->screenPending) {
					if (!Screen::Poll())
						break;
					session->screenPending = false;
					session->screen = Screen::Take();
					StartMeshes(*session);
					StartTiming(*session);
					break;
				}
				// Epochs from before the window are not the capture's.
				(void)RenderGraphRuntime::Get().TakeCapturedEpochs();
				if (!Diagnostics::MeshCapture::OnPresent()) {
					// The timings' wait starts after it.
					session->primingDeadline = std::chrono::steady_clock::now() + kPrimingTimeout;
					break;
				}
				for (auto& [section, state] : Diagnostics::MeshCapture::TakeNotes())
					session->Note(std::move(section), std::move(state));
				auto& runtime = RenderGraphRuntime::Get();
				const auto dclf = Dclf();
				// DCLF's main opaque epoch when DCLF draws: its kept recording is the one the switch must have rebuilt.
				const bool ready = dclf.installed && dclf.unavailableReason.empty() ? runtime.CaptureTimingReady(RenderGraphRuntime::Segment::MainOpaque) :
				                                                                      runtime.CaptureTimingReady();
				if (ready) {
					session->Note("gpu timing", "ok");
					StartWindow(session);
				} else if (std::chrono::steady_clock::now() > session->primingDeadline) {
					session->Note("gpu timing", fmt::format("failed: no epoch timed per pass completed within {} s of the request; the window started without one",
													kPrimingTimeout.count()));
					StartWindow(session);
				}
				break;
			}
		case Phase::Recording:
			{
				if (!session)
					break;
				PollVram(*session);
				TakeEpochs(*session);
				TakeD3D11Frames(*session);
				Sample(session);
				if (session->ui && ::RenderGraph::Engine::Scaleform::UiTrace::OnPresent())
					WriteUiTrace(*session);
				const auto elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - session->start).count();
				progress = std::min(1.0f, elapsed / session->seconds);
				if (elapsed >= session->seconds)
					EndWindow(session);
				break;
			}
		case Phase::Finishing:
			{
				if (!session)
					break;
				PollVram(*session);
				TakeEpochs(*session);
				TakeD3D11Frames(*session);
				const bool laneDone = session->laneDone.load(std::memory_order_acquire) >= session->laneAsked.load(std::memory_order_acquire);
				// The window's last frames' epochs complete a few frames after it, and the address space walks run on a worker.
				const bool gpuDone = (!session->gpuTiming || session->lastEpochRenderFrame >= session->endRenderFrame) &&
				                     (!session->d3d11Timing || session->lastD3D11Frame >= session->endRenderFrame);
				const bool jobsDone = session->jobsDone.load(std::memory_order_acquire) >= session->jobsAsked.load(std::memory_order_acquire);
				// The shadows section's last shot may still be on its way to its file.
				const bool shotsDone = !session->shadows || !globals::features::screenshotFeature.ScriptedCapturesPending();
				const bool vramDone = session->vramLabel.empty();
				// A portal dump taken in the window waits for the first full judge's roots.
				const bool portalsDone = Features::Portals::CaptureDump::Settled();
				if ((laneDone && shotsDone && vramDone && gpuDone && jobsDone && portalsDone && ++session->finishFrames >= 2) ||
					std::chrono::steady_clock::now() > session->finishDeadline) {
					if (!vramDone)
						WriteVram(*session, true);
					Finish(session);
				}
				break;
			}
		default:
			break;
		}
	}

	void RunSceneLaneWork()
	{
		if (!laneWanted.exchange(false, std::memory_order_acq_rel))
			return;
		std::vector<LaneRequest> requests;
		{
			std::lock_guard lock(laneMutex);
			requests.swap(laneRequests);
		}
		for (auto& request : requests) {
			const auto s = request.session.lock();
			if (!s)
				continue;
			const auto dir = s->dir / request.label;
			try {
				auto& coordinator = Scene::Coordinator::Get();
				WriteText(*s, dir / "fades.json", coordinator.FadeCensus().dump(1), request.label + "/fades.json");
				std::string growth;
				for (const auto& line : coordinator.SceneGrowthLines())
					growth += line + '\n';
				WriteText(*s, dir / "scene-growth.txt", growth, request.label + "/scene-growth.txt");
			} catch (const std::exception& e) {
				s->Note(request.label + "/scene", fmt::format("failed: {}", e.what()));
			}
			s->laneDone.fetch_add(1, std::memory_order_acq_rel);
		}
	}

	void DrawControls()
	{
		const auto status = GetStatus();
		switch (status.phase) {
		case Phase::Idle:
			{
				if (Util::LabeledButton("##DclfCapture", Icons::TI(ICON_TI_FILE_EXPORT), T("feature.dclf.capture.button", "Create diagnostic capture")))
					Request(static_cast<float>(menuSeconds), false);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T("feature.dclf.capture.button_tooltip",
						"Records what DCLF is doing for a few seconds and writes one zip to send to the developer. Press it while the problem is "
						"visible (slow frames, see-through characters), then close the menu: the capture starts two seconds later. The zip "
						"holds your logs, settings, load order and a screenshot."));
				ImGui::SameLine();
				ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
				ImGui::SliderInt("##DclfCaptureSeconds", &menuSeconds, 5, 30, T("feature.dclf.capture.seconds", "%d s"));
				break;
			}
		case Phase::Armed:
			ImGui::TextWrapped("%s", T("feature.dclf.capture.armed", "Close the menu: the capture starts two seconds after it closes."));
			if (Util::Button(T("common.cancel", "Cancel")))
				Cancel();
			break;
		case Phase::Priming:
			ImGui::TextWrapped("%s", T("feature.dclf.capture.priming", "Waiting for the GPU's timings: the capture starts with the next timed frame."));
			if (Util::Button(T("common.cancel", "Cancel")))
				Cancel();
			break;
		case Phase::Recording:
			ImGui::ProgressBar(status.progress, ImVec2(ImGui::GetFontSize() * 16.0f, 0.0f), T("feature.dclf.capture.recording", "Recording"));
			ImGui::SameLine();
			if (Util::Button(T("common.cancel", "Cancel")))
				Cancel();
			break;
		case Phase::Finishing:
		case Phase::Packaging:
			ImGui::TextUnformatted(T("feature.dclf.capture.packaging", "Writing the capture..."));
			break;
		}
		if (status.phase == Phase::Idle && !status.lastResult.empty()) {
			ImGui::TextWrapped("%s %s", T("feature.dclf.capture.last", "Last capture:"), Util::PathHelpers::ToUtf8(status.lastResult).c_str());
			if (Util::Button(T("feature.dclf.capture.show", "Show in folder")))
				Util::FileHelpers::OpenWithShell(status.lastResult.parent_path());
		}
		if (!status.lastError.empty())
			ImGui::TextWrapped("%s", status.lastError.c_str());
		// The AMD GPU capture's setting and its tool's status.
		Radeon::DrawControls();
	}
}
