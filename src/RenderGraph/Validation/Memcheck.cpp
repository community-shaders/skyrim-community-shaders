#include "RenderGraph/Validation/Memcheck.h"

#include "RenderGraph/Fatal.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <rhi_memcheck.h>

#if BASICRHI_ENABLE_MEMCHECK
#	include <rhi_memcheck_config.h>
#	include <rhi_memcheck_layer.h>

#	include <chrono>
#	include <ctime>
#endif

namespace RenderGraph::Memcheck
{
#if BASICRHI_ENABLE_MEMCHECK
	namespace
	{
		bool g_installed = false;
		bool g_content = false;

		// Stop::First and Stop::Break end the game here; a test run ends with "fatal: memcheck: <kind> in '<pass>'".
		void OnFatal(const char* a_message) noexcept { RenderGraph::Fatal("memcheck", a_message); }

		/** @brief Where findings go without ORG_MEMCHECK_DIR: a folder per session beside the log. */
		std::string SessionFolder()
		{
			const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
			std::tm local{};
			localtime_s(&local, &now);
			char stamp[32];
			std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
			return (Switches::Directory() / "CommunityShaders-Memcheck" / stamp).string();
		}

		void Report()
		{
			rhi::memcheck::WriteSummary();
			const auto counters = rhi::memcheck::GetCounters();
			::Testing::SetReport("memcheck", nlohmann::json{
												 { "errors", counters.errors },
												 { "warnings", counters.warnings },
												 { "self_test_findings", counters.selfTestFindings },
												 { "boundaries", counters.boundaries },
												 { "guard_checks", counters.guardChecks },
												 { "guards_live", counters.guardsLive },
												 { "guards_unchecked", counters.guardsUnchecked },
												 { "items_checked", counters.itemsChecked },
												 { "bytes_checked", counters.bytesChecked },
												 { "lists_checked", counters.listsChecked },
												 { "unannotated_lists", counters.unannotatedLists },
											 });
		}
	}

	void Install(rhi::Device& a_device)
	{
		auto read = rhi::memcheck::ConfigFromSwitches([](std::string_view a_name) { return Switches::Find(a_name); });
		if (!read.error.empty()) {
			logger::error("[MEMCHECK] {}", read.error);
			return;
		}
		if (read.config.mode == rhi::memcheck::Mode::Off)
			return;
		for (const auto& warning : read.warnings)
			logger::warn("[MEMCHECK] {}", warning);
		const auto& mode = read.mode;
		auto& config = read.config;
		if (config.dumpDir.empty())
			config.dumpDir = SessionFolder();
		config.fatal = &OnFatal;
		std::string reason;
		if (!rhi::memcheck::Install(a_device, config, reason)) {
			logger::error("[MEMCHECK] not installed: {}", reason);
			return;
		}
		g_installed = true;
		g_content = config.mode == rhi::memcheck::Mode::Content;
		logger::info("[MEMCHECK] {} mode; findings go to {}", mode, config.dumpDir);
		::Testing::RegisterExitReport(&Report);
	}

	bool Arm(std::uint32_t a_frames, std::string& a_error)
	{
		if (!g_installed || !g_content) {
			a_error = "memcheck content checks are off (ORG_MEMCHECK=content in native Vulkan mode)";
			return false;
		}
		rhi::memcheck::Arm(a_frames);
		return true;
	}
#else
	void Install(rhi::Device&)
	{
		if (const auto mode = Switches::Value("ORG_MEMCHECK"); !mode.empty() && mode != "0")
			logger::warn("[MEMCHECK] ORG_MEMCHECK={} does nothing: this build has no memcheck (CS_ORG_MEMCHECK=OFF)", mode);
	}

	bool Arm(std::uint32_t, std::string& a_error)
	{
		a_error = "this build has no memcheck (CS_ORG_MEMCHECK=OFF)";
		return false;
	}
#endif

	void DeclareFeedback(const rhi::ResourceHandle& a_buffer)
	{
		if (const auto* hooks = rhi::memcheck::Active(); hooks && hooks->declareFeedback)
			hooks->declareFeedback(a_buffer);
	}

	void DeclareOwner(const rhi::ResourceHandle& a_resource, const char* a_pass)
	{
		if (const auto* hooks = rhi::memcheck::Active(); hooks && hooks->declareOwner)
			hooks->declareOwner(a_resource, a_pass);
	}

	void Unsupported(std::string_view a_backend)
	{
		if (const auto mode = Switches::Value("ORG_MEMCHECK"); !mode.empty() && mode != "0")
			logger::warn("[MEMCHECK] ORG_MEMCHECK={} does nothing on {}: memcheck runs on native Vulkan only", mode, a_backend);
	}
}
