#pragma once

#include "EnginePorts/Scaleform/UiStream.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::Scaleform
{
	struct Command;
}

/**
 * @brief The UI trace for the DCLF capture's ui/ folder: what became of every UI draw of a few presents, and of the textures they read.
 * kGuide (UiTrace.cpp) explains the tables. Any thread. Except for On(), every entry takes the trace's lock, so check On() before a report.
 */
namespace RenderGraph::Engine::Scaleform::UiTrace
{
	namespace Detail
	{
		inline std::atomic<bool> on{ false };
	}

	inline bool On() { return Detail::on.load(std::memory_order_relaxed); }

	/** @brief Records the UI replays of the next a_presents presents. */
	void Begin(std::uint32_t a_presents);

	/** @brief Counts a present. True at the one that ends the recording. */
	bool OnPresent();

	/** @brief Whether a recording ended and waits for Write. */
	bool Finished();

	/** @brief Drops a recording, finished or not. */
	void Cancel();

	/** @brief Writes the trace into a_dir (ui/) and drops the recording. Returns each file's note for the manifest. */
	std::vector<std::pair<std::string, std::string>> Write(const std::filesystem::path& a_dir);

	/** @brief A display starts. a_refused says why nothing of it is drawn, null when it is. */
	void BeginDisplay(const char* a_refused = nullptr);
	/** @brief A new segment starts, and with it the texture indices. */
	void NewSegment();
	/** @brief The segment's display texture a_index, as the stream named it. */
	void Texture(std::int32_t a_index, const TextureInfo& a_info);
	void Draw(const Command& a_command);
	/** @brief A draw, or the rest of a display, was left out. */
	void LeftOut(const char* a_reason);
	/** @brief How the commit reads the segment's display texture a_index, and a_failure when it can't. */
	void Resolved(std::size_t a_index, const char* a_read, std::string a_failure = {});
	/** @brief The segment was submitted. a_refused says why the graph did not draw it, null when it did. */
	void Segment(const char* a_refused);
}
