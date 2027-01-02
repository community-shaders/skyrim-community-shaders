// The screenshot, late look's state, and the trace that the UI keeps while a capture records.

#include "SectionsInternal.h"

#include "EnginePorts/Scaleform/UiTrace.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/ScreenshotFeature.h"
#include "Globals.h"

namespace Diagnostics::Sections
{
	namespace
	{
		namespace UiTrace = RenderGraph::Engine::Scaleform::UiTrace;

		/** @brief The sections that disturb the frame wait for its file. */
		class Screenshot final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				on = globals::features::screenshotFeature.loaded;
				if (!on) {
					a_context.Note("screenshot.png", "skipped: the Screenshot feature is off");
					return;
				}
				file = a_context.Folder() / "screenshot.png";
				globals::features::screenshotFeature.RequestCapture(file, 0, -1, a_context.Hold());
			}
			bool Poll(Capture::Context& a_context) override { return !on || a_context.LastPoll() || !globals::features::screenshotFeature.ScriptedCapturesPending(); }
			void Write(Capture::Writer& a_writer) override
			{
				if (!on)
					return;
				// Its extension follows the player's screenshot format.
				for (const auto* extension : { ".png", ".avif", ".bmp" })
					if (std::filesystem::exists(std::filesystem::path(file).replace_extension(extension)))
						return;
				a_writer.Note("screenshot.png", "failed: it was not written in time");
			}

		private:
			std::filesystem::path file;
			bool on = false;
		};

		/** @brief ui/: every UI draw of the window's first Presents. */
		class UiDraws final : public Capture::Contributor
		{
		public:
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
	}

	void RegisterTraces()
	{
		Capture::Register({ .name = "screenshot.png", .stage = Capture::Stage::AsPlayed }, std::make_unique<Screenshot>());
		Capture::RegisterSnapshot("late-look.txt", Capture::Thread::Render, Capture::Moment::End, [](std::string_view) { return CameraLatency::LateLook::Report(); });
		Capture::Register({ .name = "ui" }, std::make_unique<UiDraws>());
	}
}
