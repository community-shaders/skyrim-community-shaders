#pragma once

#include "TextureStreaming/Streamer.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief The log's account of the memory file textures take: the windows and why each has its size, windows that something still holds after
 * their texture let go of them, and the files the engine loaded whole.
 */
namespace TextureStreaming::Report
{
	struct Streamed
	{
		std::string path;
		const char* cause = "";     // why its window has the size it has
		const char* pinnedBy = "";  // the source file of the code that pinned it to full size, if any did
		std::uint64_t bytes = 0;    // its window's
		std::uint64_t wantedBytes = 0;
		std::uint64_t fullBytes = 0;
	};

	/** @brief The engine's own load took this file, for a_reason (a literal). a_name is the stream's, as the engine names its texture. Any thread. */
	void NoteLeft(std::string_view a_name, const char* a_reason);

	/** @brief Any thread. Visits every texture and memory block, so not every frame. */
	void Write(std::string_view a_why, const Stats& a_stats, const std::vector<Streamed>& a_streamed);
}
