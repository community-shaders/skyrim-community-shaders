// The screenshot, and the traces code outside the scene renderer keeps while a capture records: late look, motion and the UI.

#include "SectionsInternal.h"

#include "EnginePorts/Scaleform/UiTrace.h"
#include "Features/CameraLatencyFix.h"
#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/MotionTrace.h"

namespace Diagnostics::Sections
{
	namespace
	{
		namespace LateLook = CameraLatency::LateLook;
		namespace UiTrace = RenderGraph::Engine::Scaleform::UiTrace;

		std::string RowsState(std::uint64_t a_dropped)
		{
			return a_dropped ? fmt::format("ok, {} rows past capacity left out", a_dropped) : std::string("ok");
		}

		/** @brief screenshot.png: the frame as the player saw it. The sections that disturb the frame wait for its file. */
		class Screenshot final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				file = a_context.Folder() / "screenshot.png";
				globals::features::screenshotFeature.RequestCapture(file, 0, -1, a_context.Hold());
			}
			bool Poll(Capture::Context& a_context) override { return a_context.LastPoll() || !globals::features::screenshotFeature.ScriptedCapturesPending(); }
			void Write(Capture::Writer& a_writer) override
			{
				// Its extension follows the player's screenshot format.
				for (const auto* extension : { ".png", ".avif", ".bmp" })
					if (std::filesystem::exists(std::filesystem::path(file).replace_extension(extension)))
						return;
				a_writer.Note("screenshot.png", "failed: it was not written in time");
			}

		private:
			std::filesystem::path file;
		};

		/** @brief start/ and end/late-look.txt, and late-look/: a row for each render, look application and snapshot of the window. */
		class LateLookTrace final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				files = {};
				on = globals::features::cameraLatencyFix.loaded && CameraLatency::InputTap::Installed();
				if (!on) {
					for (const auto* name : { "start/late-look.txt", "end/late-look.txt" })
						a_context.Note(name, "skipped: late look is not installed (Camera Latency Fix off, or not the native renderer)");
					return;
				}
				LateLook::BeginTrace();
				files.push_back({ "start/late-look.txt", LateLook::Report(false) });
			}
			void End(Capture::Context&) override
			{
				if (!on)
					return;
				LateLook::LogStatsNow();
				auto trace = LateLook::EndTrace();
				files.push_back({ "end/late-look.txt", LateLook::Report(true) });
				files.push_back({ "late-look/renders.csv", std::move(trace.renders), RowsState(trace.rendersDropped) });
				files.push_back({ "late-look/applies.csv", std::move(trace.applies), RowsState(trace.appliesDropped) });
				files.push_back({ "late-look/updates.csv", std::move(trace.updates), RowsState(trace.updatesDropped) });
			}
			void Cancel() override
			{
				files = {};
				if (LateLook::Recording())
					(void)LateLook::EndTrace();
			}
			bool Armed() const override { return LateLook::Recording(); }
			void Write(Capture::Writer& a_writer) override { Capture::WriteFiles(a_writer, std::exchange(files, {})); }

		private:
			bool on = false;
			Capture::Files files;
		};

		/** @brief ui/: every UI draw of the window's first Presents, what its textures resolved to, and dumps of them. */
		class UiDraws final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				return RenderGraph::Engine::Native::Active() ? std::string{} : "native modes only (the UI trace follows native's UI replay)";
			}
			void Begin(Capture::Context&) override
			{
				// A repeated render's replay is among this many.
				constexpr std::uint32_t kPresents = 3;
				UiTrace::Begin(kPresents);
				on = true;
			}
			void Sample(Capture::Context& a_context) override
			{
				if (on && UiTrace::OnPresent())
					WriteTo(a_context);
			}
			void End(Capture::Context& a_context) override
			{
				if (on)
					WriteTo(a_context);
			}
			void Cancel() override
			{
				UiTrace::Cancel();
				on = false;
			}
			bool Armed() const override { return UiTrace::On() || UiTrace::Finished(); }

		private:
			void WriteTo(Capture::Context& a_context)
			{
				on = false;
				for (auto& [name, state] : UiTrace::Write(a_context.Folder("ui")))
					a_context.Note(std::move(name), std::move(state));
			}
			bool on = false;
		};

		Capture::Files EndMotion(Capture::Context&)
		{
			auto trace = Snapshot::MotionTrace::End();
			return { { "motion/updates.csv", std::move(trace.updates), RowsState(trace.updatesDropped) },
				{ "motion/renders.csv", std::move(trace.renders), RowsState(trace.rendersDropped) },
				{ "motion/firstperson.csv", std::move(trace.firstPerson), RowsState(trace.firstPersonDropped) } };
		}
	}

	void RegisterTraces()
	{
		Capture::Register({ .name = "screenshot.png", .stage = Capture::Stage::AsPlayed }, std::make_unique<Screenshot>());
		// Each update's and each render's timing, with both presentation clocks.
		Capture::RegisterRecorder({ .name = "motion" },
			{ .unavailable = [] { return Snapshot::MotionTrace::kBuilt ? std::string{} : "this build leaves the motion record out"; },
				.begin = [](Capture::Context&) { Snapshot::MotionTrace::Begin(); },
				.end = &EndMotion,
				.cancel = [] {
					if (Snapshot::MotionTrace::Recording())
						(void)Snapshot::MotionTrace::End(); },
				.armed = [] { return Snapshot::MotionTrace::Recording(); } });
		Capture::Register({ .name = "late-look" }, std::make_unique<LateLookTrace>());
		Capture::Register({ .name = "ui" }, std::make_unique<UiDraws>());
	}
}
