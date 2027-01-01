// The one detour of the renderer's ReleaseTriShape.

#include "EnginePorts/Buffers/BufferBacking.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "Utils/CodeAddress.h"

#include <atomic>
#include <intrin.h>

namespace RenderGraph::Engine::Buffers
{
	namespace
	{
		std::atomic<PluginReleaseHandler> g_onPluginRelease{ nullptr };

		struct ReleaseTriShape
		{
			static void thunk(void* a_renderer, void* a_triShape)
			{
				// The buffer manager's virtual release jumps here, so this is the caller of that one too. A geometry's destructor is game code,
				// whoever dropped the geometry's last reference.
				const void* caller = _ReturnAddress();
				// Before the release: the address can't belong to another mesh yet when the handler takes its place in the order of writes.
				if (a_triShape && !Util::CodeAddress::IsGameCode(caller) && !Util::CodeAddress::IsOwnCode(caller))
					if (const auto handler = g_onPluginRelease.load(std::memory_order_acquire))
						handler(a_triShape, caller);
				func(a_renderer, a_triShape);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void SetPluginReleaseHandler(PluginReleaseHandler a_handler) { g_onPluginRelease.store(a_handler, std::memory_order_release); }

	namespace detail
	{
		void InstallTriShapeReleaseHook() { stl::detour_thunk<ReleaseTriShape>(REL::RelocationID(75480, 77267)); }
	}
}
