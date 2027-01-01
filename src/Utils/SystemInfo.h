#pragma once

#include <cstdint>
#include <string>

/** @brief What the PC has, for logs and diagnostics captures. No names of users or machines. */
namespace Util::SystemInfo
{
	/** @brief The processor's own name ("AMD Ryzen 7 ..."), or "unknown". */
	[[nodiscard]] std::string CpuName();

	/** @brief The monitor output that holds most of a window, and the GPU it is wired to. */
	struct WindowOutput
	{
		std::string output;                    // its device name (\\.\DISPLAY1); empty when no GPU owns the monitor
		std::string adapter;                   // the GPU that owns it
		std::string gameAdapter;               // the GPU the game renders on
		bool onGameAdapter = false;            // whether the two are the same
		std::uint32_t gameAdapterOutputs = 0;  // how many outputs the game's GPU has

		[[nodiscard]] std::string Describe() const;
	};

	/** @brief Looks through the outputs of every GPU. On a PC with several, frames go to another GPU's monitor by a copy between them. */
	[[nodiscard]] WindowOutput WindowOutputOf(HWND a_window, std::uint64_t a_gameAdapterLuid);
}
