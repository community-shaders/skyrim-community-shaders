#include "Snapshot/EngineReads.h"

#ifndef CS_RELEASE_PROFILE
#	include "Render/Runtime/LateRecordingThread.h"
#	include "RenderGraph/Native/RenderThread.h"
#	include "Utils/GameThread.h"

#	include <algorithm>
#	include <array>
#	include <string>
#endif

namespace Snapshot::EngineReads
{
	namespace
	{
		thread_local std::uint32_t t_captureDepth = 0;
	}

	CaptureScope::CaptureScope() noexcept { ++t_captureDepth; }

	CaptureScope::~CaptureScope() { --t_captureDepth; }

#ifndef CS_RELEASE_PROFILE
	namespace
	{
		std::atomic<Site*> g_misplaced{ nullptr };

		const char* NameOf(Object a_object)
		{
			static constexpr std::array<const char*, static_cast<std::size_t>(Object::Count)> kNames{ "Sky", "TES", "Player", "Camera", "ShadowState", "GraphicsState",
				"Renderer", "ShaderManagerState", "Accumulator", "Shaders", "Timer", "Calendar", "Ini", "UI", "ImageSpace", "Water", "Data", "ShadowLights", "Scene" };
			return kNames[static_cast<std::size_t>(a_object)];
		}

		/** @brief Below src/, with forward slashes, and the line. */
		std::string PlaceOf(const Site& a_site)
		{
			std::string path(a_site.where.file_name());
			std::ranges::replace(path, '\\', '/');
			if (const auto at = path.rfind("/src/"); at != std::string::npos)
				path.erase(0, at + 5);
			return fmt::format("{}:{}", path, a_site.where.line());
		}

		/** @brief Engine memory only render code writes. Every other object is game-mutated. */
		constexpr bool RenderOwned(Object a_object)
		{
			return a_object == Object::Renderer || a_object == Object::GraphicsState || a_object == Object::ShadowState || a_object == Object::Shaders ||
			       a_object == Object::Accumulator;
		}
	}

	void Site::Check() noexcept
	{
		namespace RenderThread = RenderGraph::Engine::Native::RenderThread;
		if (t_captureDepth || RenderOwned(object) || !RenderThread::Running() || GameThread::InUiFrame())
			return;
		if (!RenderThread::OnRenderThread() && !org::runtime::OnLateRecordingWorker())
			return;
		if (misplaced.fetch_add(1, std::memory_order_relaxed)) [[likely]]
			return;
		Site* head = g_misplaced.load(std::memory_order_relaxed);
		do
			next = head;
		while (!g_misplaced.compare_exchange_weak(head, this, std::memory_order_release, std::memory_order_relaxed));
		logger::warn(
			"[Snapshot] misplaced engine read: {} reads {} on the render side while the render thread runs; the game update writes it, so the value belongs in the "
			"snapshot or a ticket part",
			PlaceOf(*this), NameOf(object));
	}
#endif
}
