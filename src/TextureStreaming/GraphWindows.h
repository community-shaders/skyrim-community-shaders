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
* @brief Texture streaming's windows as ORG textures: images from ORG's allocator, wrapped for D3D11 so the shell can name them, and imported
* so DCLF binds them by index.
*
* A worker builds a window with its mips as the wrap's initial data. Nothing waits for the upload. Once the mips are in, a lane installs the window,
* also in the middle of a frame: a reader gets the old window or the new one, each with its owner. It is Static from then on.
*/
namespace TextureStreaming::GraphWindows
{
	/** @brief Render thread, after each Present. Releases let-go windows. */
	void FrameTick();
	/** @brief Held by the texture that shows it and by each DCLF import of it. */
	class Window;

	/** @brief The shell that shows a window, which a moved window's copy takes over. */
	struct Shell
	{
		/** @brief Any thread. */
		std::function<bool(const Window& a_window)> shows;
		/** @brief Render thread. Shows a_to if the shell still shows a_from. */
		std::function<bool(const std::shared_ptr<Window>& a_from, const std::shared_ptr<Window>& a_to)> replace;
	};

	/** @brief Any thread. No shell shows a_window from now on. */
	void NoteHidden(const Window& a_window);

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

	/** @brief Lives as long as a_window, as its index does. */
	ID3D11ShaderResourceView* ViewOf(const Window& a_window);
	std::uint32_t IndexOf(const Window& a_window);

	struct Upload
	{
		D3D11_TEXTURE2D_DESC desc{};               // the window's
		std::string path;                          // for names and the owner label
		std::vector<D3D11_SUBRESOURCE_DATA> mips;  // each mip's bytes, only read during the call
		/** @brief On a lane, once the mips are uploaded. */
		std::function<void(const std::shared_ptr<Window>& a_window)> install;
		Shell shell;
	};

	/**
	* @brief On a window build's thread. Makes the window. The lane installs it once its mips are in.
	* @return Done once installed. Null when no window could be made, with a_why.
	* Throws when the graph has no room for the window.
	*/
	std::shared_ptr<PendingWindow> Queue(Upload a_upload, std::string& a_why);
}
