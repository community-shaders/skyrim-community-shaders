#pragma once

#include "TextureStreaming/Streamer.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief The log's account of the memory file textures take: what is streamed and why each window has its size, what was left to the
 * engine and why, and what is alive that no texture shows. It ends with what the allocator holds beyond all of that, so memory left
 * behind shows up as a number of its own.
 */
namespace TextureStreaming::Report
{
	/** @brief One streamed texture. */
	struct Streamed
	{
		std::string path;
		const char* cause = "";     // why its window has the size it has
		const char* pinnedBy = "";  // the source file of the code that pinned it to full size, if any did
		std::uint64_t bytes = 0;    // its window's
		std::uint64_t wantedBytes = 0;
		std::uint64_t fullBytes = 0;
	};

	/**
	 * @brief The engine's own load took this file, for a_reason (a literal). a_name is the name of the stream, as the engine's texture is
	 * named after it. Any thread.
	 */
	void NoteLeft(std::string_view a_name, const char* a_reason);

	/** @brief Writes the report. a_why says what it was written for. Any thread; visits every texture and memory block, so not every frame. */
	void Write(std::string_view a_why, const Stats& a_stats, const std::vector<Streamed>& a_streamed);
}
