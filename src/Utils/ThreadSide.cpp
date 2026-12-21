#include "Utils/ThreadSide.h"

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderThread.h"
#include "Render/Runtime/LateRecordingThread.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

namespace ThreadSide
{
	namespace
	{
		std::atomic<std::uint32_t> g_renderWaits{ 0 };

		/** @brief Whether this is the first failed check of a call site. Cold path only. */
		bool FirstAt(const std::source_location& a_where)
		{
			static std::mutex lock;
			static std::vector<std::pair<const char*, std::uint32_t>> seen;
			std::scoped_lock guard(lock);
			const std::pair<const char*, std::uint32_t> site{ a_where.file_name(), a_where.line() };
			// By the file name's text: the same name may have two addresses in a build without string pooling.
			if (std::ranges::any_of(seen, [&](const auto& a_seen) { return std::string_view(a_seen.first) == site.first && a_seen.second == site.second; }))
				return false;
			seen.push_back(site);
			return true;
		}

		/** @brief Logs a failed check, once per call site. Cold path only. */
		void Note(std::string_view a_what, const std::source_location& a_where, std::string_view a_side)
		{
			if (!FirstAt(a_where))
				return;
			logger::error("[ThreadSide] {} belongs to the {} side but was used on the other thread, a race: {}:{} ({})", a_what, a_side,
				a_where.file_name(), a_where.line(), a_where.function_name());
		}
	}

	bool GameSideOfRunningSplit()
	{
		namespace RenderThread = RenderGraph::Engine::Native::RenderThread;
		return RenderThread::Running() && !RenderThread::OnRenderThread();
	}

	void ExpectRender(std::string_view a_what, std::source_location a_where)
	{
		// A late recording worker records the render thread's passes, but its state is not the worker's to read.
		if (org::runtime::OnLateRecordingWorker()) [[unlikely]]
			Note(a_what, a_where, "render thread's (reached on a late recording worker)");
		else if (GameSideOfRunningSplit()) [[unlikely]]
			Note(a_what, a_where, "render");
	}

	void ExpectGame(std::string_view a_what, std::source_location a_where)
	{
		if (RenderGraph::Engine::Native::RenderThread::OnRenderThread()) [[unlikely]]
			Note(a_what, a_where, "game");
	}

	void RefuseRenderWait(std::string_view a_what, std::source_location a_where)
	{
		namespace RenderThread = RenderGraph::Engine::Native::RenderThread;
		if (!RenderThread::OnRenderThread() && (RenderThread::Running() || !::FrameAnchors::IsMainThread()))
			return;
		g_renderWaits.fetch_add(1, std::memory_order_relaxed);
		if (FirstAt(a_where))
			logger::error("[ThreadSide] the render thread waited for {}: {}:{} ({})", a_what, a_where.file_name(), a_where.line(), a_where.function_name());
	}

	std::uint32_t TakeRenderWaits()
	{
		return g_renderWaits.exchange(0, std::memory_order_relaxed);
	}
}
