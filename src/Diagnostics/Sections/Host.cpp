#include "SectionsInternal.h"

#include "IntelPanel.h"
#include "RadeonPanel.h"
#include "Recovery.h"

#include "Diagnostics/Capture/Capture.h"
#include "Diagnostics/Capture/Rows.h"
#include "Diagnostics/History/History.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/Async/Lanes.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Clipboard.h"
#include "Utils/Clocks.h"
#include "Utils/LogTee.h"
#include "Utils/Notifications.h"
#include "Utils/UI.h"

#include <spdlog/sinks/ostream_sink.h>

#include <fstream>
#include <stdexcept>

namespace Diagnostics::Sections
{
	namespace
	{
		std::uint32_t presents = 0;  // render thread
		Scene scene;

		Capture::Keys ReadKeys()
		{
			const auto step = scene.step ? scene.step() : std::nullopt;
			return { .frame = step.value_or(presents),
				.renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0,
				.snapshot = Snapshot::CurrentId(),
				.qpc = Util::ClockTicks() };
		}

		/** @brief spdlog's own file sink takes a path in the system's code page, which lacks some folder names' letters. */
		struct LogCopy
		{
			explicit LogCopy(const std::filesystem::path& a_file) :
				file(a_file, std::ios::binary | std::ios::trunc), sink(file)
			{
				if (!file)
					throw std::runtime_error("the log's copy could not be opened");
			}
			std::ofstream file;
			spdlog::sinks::ostream_sink_mt sink;
		};

		std::function<void()> CopyLog(const std::filesystem::path& a_file)
		{
			const auto copy = std::make_shared<LogCopy>(a_file);
			const std::shared_ptr<spdlog::sinks::sink> sink(copy, &copy->sink);
			sink->set_pattern(Util::LogTee::kPattern);
			Util::LogTee::AddSink(sink);
			return [sink] {
				Util::LogTee::RemoveSink(sink);
				sink->flush();
			};
		}

		/** @brief Ready to paste into a message, and shown in Explorer. */
		void Deliver(const std::filesystem::path& a_zip)
		{
			Util::CopyFileToClipboard(a_zip);
			const std::wstring arguments = L"/select,\"" + a_zip.wstring() + L"\"";
			ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
		}
	}

	const Scene& TheScene() { return scene; }
	void SetScene(Scene a_scene) { scene = std::move(a_scene); }

	void InstallHost()
	{
		Capture::SetHost({
			.folder = [] { return logger::log_directory().value_or(std::filesystem::path{}); },
			.keys = &ReadKeys,
			.menuOpen = [] { return globals::menu && globals::menu->IsOpen(); },
			.log =
				[](Capture::Severity a_severity, std::string_view a_line) {
					if (a_severity == Capture::Severity::Error)
						logger::error("{}", a_line);
					else
						logger::info("{}", a_line);
				},
			.copyLog = &CopyLog,
			.deliver = &Deliver,
			.written =
				[](const std::filesystem::path& a_result, const std::string& a_error) {
					Util::Notifications::Show(fmt::format("{} {}", T("menu.capture.written", "Diagnostic capture written:"), a_result.filename().string()),
						a_error.empty() ? Util::Colors::GetSuccess() : Util::Colors::GetWarning());
				},
		});
		// Packaging blocks one of the Streaming class's threads, for minutes with AMD's tool. Never post a second blocking job of a capture
		// beside it.
		Capture::SetThread(Capture::Thread::Worker, [](std::string_view a_name, std::function<void()> a_job) {
			return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, a_name, std::move(a_job));
		});
		Capture::SetThread(Capture::Thread::Game, [](std::string_view, std::function<void()> a_job) {
			const auto* tasks = SKSE::GetTaskInterface();
			if (tasks)
				tasks->AddTask(std::move(a_job));
			return tasks != nullptr;
		});
	}

	void OnPresent()
	{
		++presents;
		History::OnPresent();
		Capture::OnPresent();
	}

	void Install()
	{
		InstallHost();
		Recovery::LogFound();
		RegisterTraces();
		RegisterFrameCapture();
		RegisterFrameContents();
		RegisterFrames();
		RegisterMemory();
		RegisterEnvironment();
		RegisterInput();
		Radeon::Register();
		Intel::Register();
		RegisterLogs();
		Capture::RegisterRows();
		History::Register();
	}
}
