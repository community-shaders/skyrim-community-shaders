#pragma once

#include "TextureStreaming/Streamer.h"

#include <d3d11.h>
#include <rhi_allocator.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
* @brief Texture streaming's windows as ORG textures, with CS_ORG_TEXTURE_STREAMING=1.
*
* A window is an image from ORG's allocator, wrapped for D3D11 so the shell can name it, and imported so DCLF binds it by index.
* Its mips are the wrap's initial data, which DXVK writes in its own stream (native mode uploads them in the wrap and waits). So
* frames never wait and the graph has no pass for them. A worker builds and wraps the window, and the render thread installs it after
* the next Present; from then on it is Static. The relocation mover moves a shown window by a re-version (Window::PrepareReversion):
* a copy in new memory that the shell shows in its place at the frame boundary's commit.
* On any failure the backend turns off and every window is rebuilt through D3D11, which stays the default.
*/
namespace TextureStreaming::ORG
{
	/** @brief Render thread, after each Present. Releases let-go windows and installs new ones. */
	void FrameTick();

	/** @brief Any thread. Requested, the graph is up and wraps with data, and nothing failed. */
	bool Available();

	/** @brief Held by the texture that shows it and by each DCLF import of it. */
	class Window;

	/** @brief The streamer's side of a window: the shell that shows it, which a moved window's copy takes over. */
	struct Shell
	{
		/** @brief Any thread. Whether the shell shows a_window now. */
		std::function<bool(const Window& a_window)> shows;
		/** @brief Render thread. Shows a_to in place of a_from if the shell still shows a_from, as an install does. */
		std::function<bool(const std::shared_ptr<Window>& a_from, const std::shared_ptr<Window>& a_to)> replace;
	};

	/** @brief The shell redirects the engine's binds here. Lives as long as a_window. */
	ID3D11ShaderResourceView* ViewOf(const Window& a_window);

	/** @brief For a bindless read. Lives as long as a_window. */
	std::uint32_t IndexOf(const Window& a_window);

	/**
	* @brief Any thread. Whether a_window's memory is in a block the spill pool is emptying (PlanCompaction), so a copy of it
	* made with Upload::compact moves it out.
	*/
	bool InDrainingBlock(const Window& a_window);

	/**
	* @brief The streaming worker's. Chooses the spill pool's blocks to empty (org::memory::PlanSpillDrain): new windows avoid them
	* and each is freed once empty. False when windows are not the graph's or the pool does not exist yet.
	*/
	bool PlanCompaction(rhi::ma::DrainReport& a_report);

	/** @brief For the compaction report: the live windows (shown, or still held by an import) whose memory is in a draining block. Any thread. */
	void DrainingWindows(std::uint64_t& a_count, std::uint64_t& a_bytes);

	struct Upload
	{
		D3D11_TEXTURE2D_DESC desc{};               // its top mip's size and mip count
		std::string path;                          // for names and the owner label
		std::vector<D3D11_SUBRESOURCE_DATA> mips;  // each mip's bytes, only read during the call
		/** @brief Render thread. The mips are in DXVK's stream, so the window may be shown from here on. */
		std::function<void(const std::shared_ptr<Window>& a_window)> install;
		/** @brief Render thread. The graph could not make the window, so rebuild on D3D11. */
		std::function<void()> retry;
		/** @brief A copy of a window in a draining block: it goes only where it stays, and Queue returns null rather than place it anywhere else. */
		bool compact = false;
		/** @brief The shell that will show the window, so the mover can show a copy in its place. */
		Shell shell;
	};

	/**
	* @brief On a window build's thread. Queues the window for the next FrameTick.
	* @return Done once installed or retried. Null when the graph cannot take it, and the caller builds on D3D11.
	*/
	std::shared_ptr<PendingWindow> Queue(Upload a_upload);

	/** @brief For the reports. */
	struct Counters
	{
		std::uint64_t made = 0;
		std::uint64_t installFrames = 0;
		std::uint64_t retried = 0;
		std::uint64_t installMicroseconds = 0;     // FrameTick's time on the frames that installed windows
		std::uint64_t installMaxMicroseconds = 0;  // the longest of them
		std::uint64_t movesPrepared = 0;           // re-versions the mover prepared
		std::uint64_t movesShown = 0;              // of them, shown in place of their window
		std::uint64_t movesUnshown = 0;            // windows the mover chose that no shell shows
		std::uint64_t movedBytes = 0;              // the memory of the windows moved
	};
	Counters GetCounters();
}
