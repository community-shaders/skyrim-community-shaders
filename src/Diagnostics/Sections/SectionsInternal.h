#pragma once

#include "Sections.h"

#include "Diagnostics/Capture/Helpers.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Diagnostics::Sections
{
	/** @brief An adapter's LUID. Both zero: the one the process uses most. */
	struct Luid
	{
		std::uint32_t low = 0;
		std::int32_t high = 0;
	};

	/** @brief The graph device's. */
	Luid GameAdapter();

	/** @brief environment.json's device part. Render thread. */
	nlohmann::json DeviceJson();

	const Scene& TheScene();

	/** @brief A file's text, only its head and tail when it is longer than both. Nothing when it cannot be read. Any thread. */
	std::optional<std::string> ReadClipped(const std::filesystem::path& a_path);

	/** @brief Whether a file of the log folder, by its lower-case name, is a session's log or a settings file. The next session overwrites the logs. */
	bool IsLogFile(std::string_view a_name);

	/** @brief logs/: those in a_folder, and the hang and fault reports since this session's start. False when one is missing. */
	bool WriteLogs(Capture::Writer& a_writer, const std::filesystem::path& a_folder);

	/** @brief shader-variants/: the lists of shaders and pipelines this player's game used (Util::CompiledShaders::VariantLists). */
	void WriteVariantLists(Capture::Writer& a_writer);

	void InstallHost();
	void RegisterEnvironment();
	void RegisterFrameCapture();
	void RegisterFrameContents();
	void RegisterFrames();
	void RegisterInput();
	void RegisterLogs();
	void RegisterMemory();
	void RegisterTraces();
}
