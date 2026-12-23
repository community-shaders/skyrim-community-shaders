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
* In the graph modes a window that cannot be made stops the game. Windows built before the graph is up are D3D11's.
*/
namespace TextureStreaming::ORG
{
	/** @brief Render thread, after each Present. Releases let-go windows and installs new ones. */
	void FrameTick();

	/** @brief Any thread. Requested, and the graph is up. */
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

	/** @brief Any thread. No shell shows a_window from now on; the reports count from here how long it stays alive. */
	void NoteHidden(const Window& a_window);

	/** @brief One window that is alive, for the reports. */
	struct LiveWindow
	{
		std::string path;
		std::uint64_t bytes = 0;
		bool shown = false;
		double hiddenSeconds = -1.0;  // since its shell stopped showing it; negative if none has yet
		long holders = 0;             // the shell that shows it, imports, and a move under way
	};
	/** @brief Any thread; the last holder may let a window go on this thread. */
	std::vector<LiveWindow> LiveWindows();

	/** @brief The windows let go whose release the next FrameTick begins. */
	struct Waiting
	{
		std::uint64_t count = 0;
		std::uint64_t bytes = 0;
	};
	Waiting WaitingForRelease();

	/** @brief The shell redirects the engine's binds here. Lives as long as a_window. */
	ID3D11ShaderResourceView* ViewOf(const Window& a_window);

	/** @brief For a bindless read. Lives as long as a_window. */
	std::uint32_t IndexOf(const Window& a_window);

	struct Upload
	{
		D3D11_TEXTURE2D_DESC desc{};               // its top mip's size and mip count
		std::string path;                          // for names and the owner label
		std::vector<D3D11_SUBRESOURCE_DATA> mips;  // each mip's bytes, only read during the call
		/** @brief Render thread. The mips are in DXVK's stream, so the window may be shown from here on. */
		std::function<void(const std::shared_ptr<Window>& a_window)> install;
		/** @brief The shell that will show the window, so the mover can show a copy in its place. */
		Shell shell;
	};

	/**
	* @brief On a window build's thread, while Available. Makes the window and queues it for the next FrameTick.
	* @return Done once installed. Null only while the game exits.
	*/
	std::shared_ptr<PendingWindow> Queue(Upload a_upload);

	/** @brief For the reports. */
	struct Counters
	{
		std::uint64_t made = 0;
		std::uint64_t installFrames = 0;
		std::uint64_t installMicroseconds = 0;     // FrameTick's time on the frames that installed windows
		std::uint64_t installMaxMicroseconds = 0;  // the longest of them
		std::uint64_t movesPrepared = 0;           // re-versions the mover prepared
		std::uint64_t movesShown = 0;              // of them, shown in place of their window
		std::uint64_t movesUnshown = 0;            // windows the mover chose that no shell shows
		std::uint64_t movedBytes = 0;              // the memory of the windows moved
	};
	Counters GetCounters();
}
