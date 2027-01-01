#include "RenderGraph/Validation/Memcheck.h"

#include "GameExit.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Format.h"
#include "Utils/Switches.h"

#include <rhi_memcheck.h>

#if BASICRHI_ENABLE_MEMCHECK
#	include <rhi_memcheck_config.h>
#	include <rhi_memcheck_layer.h>

#	include <chrono>
#endif

namespace RenderGraph::Memcheck
{
#if BASICRHI_ENABLE_MEMCHECK
	namespace
	{
		bool g_installed = false;
		bool g_content = false;

		// Stop::First and Stop::Break end the game here.
		void OnFatal(const char* a_message) noexcept { RenderGraph::Fatal("memcheck", a_message); }

		/** @brief Where findings go without ORG_MEMCHECK_DIR: a folder per session beside the log. */
		std::string SessionFolder()
		{
			return (Switches::Directory() / "CommunityShaders-Memcheck" / Util::FileStamp()).string();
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
		GameExit::OnExit([] { rhi::memcheck::WriteSummary(); });
	}

	bool Arm(std::uint32_t a_frames, std::string& a_error)
	{
		if (!g_installed || !g_content) {
			a_error = "memcheck content checks are off (ORG_MEMCHECK=content on Vulkan)";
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

	void Unsupported(std::string_view a_backend)
	{
		if (const auto mode = Switches::Value("ORG_MEMCHECK"); !mode.empty() && mode != "0")
			logger::warn("[MEMCHECK] ORG_MEMCHECK={} does nothing on {}: memcheck runs on native Vulkan only", mode, a_backend);
	}
}
