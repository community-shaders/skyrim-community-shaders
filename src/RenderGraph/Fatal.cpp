#include "RenderGraph/Fatal.h"

#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Testing/Testing.h"
#include "Utils/FileSystem.h"

#include <Render/LatchBlock.h>
#include <rhi.h>

namespace RenderGraph
{
	namespace
	{
		thread_local std::string t_hint;

		std::string MessageFor(std::string_view a_details, const FatalHelp& a_help)
		{
			std::string text = T("ui.fatal.intro", "Community Shaders ran into a problem and Skyrim has to close.");
			text += "\n\n";
			text += a_help.what.empty() ? T("ui.fatal.general", "Something went wrong while it was drawing the game.") : a_help.what;
			const auto advice = !t_hint.empty() ? t_hint : !a_help.advice.empty() ? a_help.advice : a_help.what.empty() ? GeneralFatalAdvice() : std::string();
			if (!advice.empty())
				text += fmt::format("\n\n{}\n{}", T("ui.fatal.try", "What you can try:"), advice);
			text += "\n\n" + I18n::GetSingleton()->Format("ui.fatal.report", { { "log", Util::PathHelpers::GetLogPath().string() }, { "details", std::string(a_details) } },
								   "If you report this, please attach the log file:\n{log}\n\nTechnical details:\n{details}");
			return text;
		}
	}

	std::string GeneralFatalAdvice()
	{
		// Says nothing of the running mode: this also serves errors found while the mode is being chosen.
		return I18n::GetSingleton()->Format("ui.fatal.advice", { { "ini", Util::PathHelpers::GetFeatureIniPath("GraphicsAPI").string() } },
			"Start the game again. If it keeps happening, choose another graphics API in the Community Shaders menu (Graphics API), or with "
			"these lines in {ini}:\n\n[Override]\nMode = dxvk\n\nIf it already uses dxvk, try d3d11.");
	}

	FatalHint::FatalHint(std::string a_hint) { t_hint = std::move(a_hint); }
	FatalHint::~FatalHint() { t_hint.clear(); }

	void Fatal(std::string_view a_area, std::string_view a_why, const FatalHelp& a_help)
	{
		const auto details = fmt::format("{}: {}", a_area, a_why);
		logger::critical("[ORG] fatal: {}", details);
		spdlog::default_logger()->flush();
		// An error on a lost device often surfaces here first, on another thread than the one that saw the loss. Ending the process
		// now would cut BasicRHI's loss report short, before the fault (Vulkan's device fault, D3D12's DRED) is read. The wait ends
		// with the report and is skipped when none is running.
		rhi::WaitForDeviceLossReports();
		// A test run ends here with the outcome failed. The message box would hold the game.
		Testing::ReportFatal(details);
		// The box stops this thread until the player closes it, which is not a hang.
		HangWatchdog::Ignore();
		const auto text = stl::utf8_to_utf16(MessageFor(details, a_help)).value_or(L"Community Shaders ran into a problem and Skyrim has to close.");
		// On top, since the game's window can cover the whole screen.
		::MessageBoxW(nullptr, text.c_str(), L"Community Shaders", MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
		::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
		std::abort();  // not reached; TerminateProcess is not declared noreturn
	}

	std::function<void(std::string_view)> FatalHandler(std::string_view a_area)
	{
		return [area = std::string(a_area)](std::string_view a_why) { Fatal(area, a_why); };
	}

	org::GraphHost& RequireGraphHost(std::string_view a_area)
	{
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.Host();
		if (!host || !runtime.IsActive())
			Fatal(a_area, "the render graph is not running at its setup");
		return *host;
	}

	std::shared_ptr<org::LatchBlock> MakeLatch(std::string a_name, std::uint32_t a_bytes)
	{
		try {
			return org::LatchBlock::Create(std::move(a_name), a_bytes);
		} catch (const std::exception& e) {
			Fatal("latch block", e.what());
		}
	}
}
