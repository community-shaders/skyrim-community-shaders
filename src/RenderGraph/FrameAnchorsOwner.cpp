// Frame anchors: the main thread, and the thread that owns rendering.

#include "RenderGraph/FrameAnchorsInternal.h"

#include <Render/LatchBlock.h>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		std::atomic<DWORD> mainThread{ 0 };
		std::atomic<DWORD> renderOwner{ 0 };  // 0 is the main thread, before the first claim
		std::atomic<std::uint64_t> ownerChanges{ 0 };

		DWORD Owner()
		{
			const DWORD stored = renderOwner.load(std::memory_order_acquire);
			return stored ? stored : mainThread.load(std::memory_order_acquire);
		}
	}

	void LatchMainThread()
	{
		mainThread.store(::GetCurrentThreadId(), std::memory_order_release);
	}

	bool IsMainThread()
	{
		return ::GetCurrentThreadId() == mainThread.load(std::memory_order_acquire);
	}

	bool IsRenderOwner()
	{
		const DWORD main = mainThread.load(std::memory_order_acquire);
		const DWORD self = ::GetCurrentThreadId();
		if (main == 0)
			return true;
		return Owner() == self;
	}

	void ClaimRenderOwnership()
	{
		if (mainThread.load(std::memory_order_acquire) == 0)
			return;
		const DWORD self = ::GetCurrentThreadId();
		if (Owner() == self)
			return;
		// Before the anchors' lock, since a pass recorded there may take it.
		RenderGraphRuntime::Get().DrainSubmissions("render ownership moved", true);
		// No claim lands inside another thread's run or a main-thread Register.
		auto lock = Guard();
		const DWORD previous = Owner();
		if (previous == self)
			return;
		renderOwner.store(self, std::memory_order_release);
		const auto changes = ownerChanges.fetch_add(1, std::memory_order_acq_rel) + 1;
		RenderGraphRuntime::Get().MoveOwnerThread();
		// An open stage's staging run moves with ownership.
		auto& state = Anchors();
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.stagingWindow[d])
				org::LatchBlock::TransferWrites(state.stagingRun[d].lease);
		if (changes <= 32 || changes % 1000 == 0)
			logger::info("[ORG] render ownership: thread {} begins a frame and takes it from thread {} (change {})", self, previous, changes);
	}
}
