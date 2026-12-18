#pragma once

#include "RenderGraph/Engine/Scaleform/UiStream.h"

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
	struct Display;
}

/**
 * @brief The UI trace for the DCLF capture's ui/ folder (native mode): what became of every UI draw of a few presents.
 *
 * While it records, the replay (Renderer.cpp) and the graph path (Passes.cpp) report each stream, display, draw, left-out draw,
 * texture and segment, and the commit reports what each texture resolved to. Write() turns that into CSV tables, a summary,
 * the CS UI texture census and image dumps of the textures the traced draws read, with a README on how to read them.
 * Off, each hook site costs one relaxed atomic load. Render thread throughout.
 */
namespace RenderGraph::Engine::Scaleform::UiTrace
{
	namespace Detail
	{
		inline std::atomic<bool> on{ false };
	}

	/** @brief Whether the trace records now. Any thread. */
	inline bool On() { return Detail::on.load(std::memory_order_relaxed); }

	/** @brief Records the UI replays of the next a_presents presents. Native mode only; does nothing elsewhere. */
	void Begin(std::uint32_t a_presents);

	/** @brief Counts a present while recording. Returns true at the present that ends the recording. */
	bool OnPresent();

	/** @brief Whether a recording ended and waits for Write. */
	bool Finished();

	/** @brief Drops a recording, finished or not. */
	void Cancel();

	/**
	 * @brief Writes the trace into a_dir (ui/): the tables, summary.txt, resources.csv, the texture dumps and README.txt, and
	 * drops the recording. Returns each file's note for the manifest ("ok", "skipped: ...", "failed: ..."). The dumps read
	 * textures back through the UI's device, so the render owner calls it.
	 */
	std::vector<std::pair<std::string, std::string>> Write(const std::filesystem::path& a_dir);

	/** @name The replay's reports (Renderer.cpp). Called only while On(). */
	/** @{ */
	/** @brief A stream's replay starts; a_applied uploads were applied for it. */
	void Stream(const UiStream& a_stream, std::size_t a_applied);
	/** @brief The replay is at command a_index of the stream. */
	void At(std::size_t a_index, UiOp a_op);
	/** @brief A display began and is captured onto a_display's target. */
	void BeginDisplay(const Display& a_display, bool a_videoMode);
	/** @brief A display was refused at BeginDisplay (a_reason). */
	void RefusedDisplay(const char* a_reason);
	/** @brief The segment's display texture a_index is a_key's view, as the stream named it. */
	void Texture(std::int32_t a_index, const RE::GTexture* a_key, const TextureInfo& a_info);
	/** @brief A draw went into the segment. */
	void Draw(const Command& a_command);
	/** @brief A draw, or the rest of a display, was left out. */
	void LeftOut(const char* a_reason);
	/** @brief The segment was submitted: a_drawn, or refused for a_reason (a_lagged: schedule lag, drawn later). */
	void Segment(const Display& a_display, bool a_drawn, const char* a_reason, bool a_lagged);
	/** @brief A new segment starts (the display's texture indices start again). */
	void NewSegment();
	/** @} */

	/** @name The graph path's reports (Passes.cpp). Called only while On(). */
	/** @{ */
	/** @brief The surface the segment draws onto. */
	void Surface(const char* a_name, std::int32_t a_scratch, std::uint32_t a_colourFormat, std::uint32_t a_depthFormat, std::uint32_t a_width,
		std::uint32_t a_height, bool a_masks);
	/** @brief Display texture a_index resolved at the commit: how its read is declared, its descriptor index or why there is none. */
	void Resolved(std::size_t a_index, const char* a_read, std::uint32_t a_binding, std::string a_failure);
	/** @brief Draw a_command of the segment has no pipeline in the adopted revision, so its gate stays shut. */
	void NoProgram(std::size_t a_command);
	/** @} */
}
