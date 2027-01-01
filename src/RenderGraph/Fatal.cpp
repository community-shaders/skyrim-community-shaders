#include "RenderGraph/Fatal.h"

#include "Aftermath.h"
#include "Diagnostics/Sections/Recovery.h"
#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "RenderGraph/Native/DeviceLoss.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/FileSystem.h"
#include "Utils/Wine.h"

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
			const auto advice = !t_hint.empty() ? t_hint : !a_help.advice.empty() ? a_help.advice :
			                                           a_help.what.empty()        ? GeneralFatalAdvice() :
			                                                                        std::string();
			if (!advice.empty())
				text += fmt::format("\n\n{}\n{}", T("ui.fatal.try", "What you can try:"), advice);
			text += "\n\n" + I18n::GetSingleton()->Format("ui.fatal.report", { { "log", Util::PathHelpers::ToUtf8(Util::PathHelpers::GetLogPath()) }, { "details", std::string(a_details) } },
								 "If you report this, please attach the log file:\n{log}\n\nTechnical details:\n{details}");
			return text;
		}
	}

	std::string GeneralFatalAdvice()
	{
		// Linux has no DirectX 12 to change to (Features/GraphicsAPI.cpp).
		if (Util::Wine::OnLinux())
			return T("ui.fatal.advice_linux", "Start the game again. If it keeps happening, update the GPU driver.");
		// Names no mode, as one may still be being chosen.
		return I18n::GetSingleton()->Format("ui.fatal.advice", { { "ini", Util::PathHelpers::ToUtf8(Util::PathHelpers::GetFeatureIniPath("GraphicsAPI")) } },
			"Start the game again. If it keeps happening, choose another graphics API in the Community Shaders menu (Graphics API), or with "
			"these lines in {ini}:\n\n[Override]\nMode = d3d12\n\nIf it already uses d3d12, try vulkan.");
	}

	FatalHint::FatalHint(std::string a_hint) { t_hint = std::move(a_hint); }
	FatalHint::~FatalHint() { t_hint.clear(); }

	void Fatal(std::string_view a_area, std::string_view a_why, const FatalHelp& a_help)
	{
		const auto details = fmt::format("{}: {}", a_area, a_why);
		logger::critical("[ORG] fatal: {}", details);
		spdlog::default_logger()->flush();
		// A lost device often surfaces here first. Ending the process now would cut BasicRHI's report short, before the fault is read.
		rhi::WaitForDeviceLossReports();
		if (Engine::Native::DeviceLoss::Seen()) {
			Diagnostics::Sections::Recovery::NoteDeviceLost();
			Aftermath::WaitForDump();
		}
		HangWatchdog::Ignore();  // the box is not a hang
		const auto text = stl::utf8_to_utf16(MessageFor(details, a_help)).value_or(L"Community Shaders ran into a problem and Skyrim has to close.");
		::MessageBoxW(nullptr, text.c_str(), L"Community Shaders", MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
		::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
		std::abort();  // not reached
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
}
