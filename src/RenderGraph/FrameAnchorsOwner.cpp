// Frame anchors: which thread is the main thread, and which thread owns rendering in the graph modes.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include "EngineZones.h"
#include "Globals.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraph/Engine/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Utils/Hash.h"

#include <DirectXTex.h>
#include <Render/LatchBlock.h>
#include <Render/PassExecutionContext.h>
#include <Render/PreparedPass.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <source_location>
#include <typeindex>

namespace FrameAnchors
{
	using namespace detail;

	namespace
	{
		std::atomic<DWORD> mainThread{ 0 };
		// In the graph modes, the thread that owns rendering. 0 means the main thread, before the first claim.
		std::atomic<DWORD> renderOwner{ 0 };
		std::atomic<std::uint64_t> ownerChanges{ 0 };

		/** @brief The thread that owns rendering now: the last claim's, or the main thread before any. */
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
		if (!RenderGraph::Engine::GraphMode()) {
			// A loading screen presents from a job thread (SE 38085). The anchor state belongs to the main thread,
			// so first-run work waits for the next main-thread frame.
			if (main == self)
				return true;
			static std::atomic_flag logged;
			if (!logged.test_and_set())
				logger::info("[ORG] frame anchors: a call on thread {} (a loading screen or a movie), not the main thread {}: the graph waits for the main thread",
					self, main);
			return false;
		}
		return Owner() == self;
	}

	void ClaimRenderOwnership()
	{
		if (!RenderGraph::Engine::GraphMode() || mainThread.load(std::memory_order_acquire) == 0)
			return;
		const DWORD self = ::GetCurrentThreadId();
		// Every engine frame begins here: most claims are by the thread that already owns rendering.
		if (Owner() == self)
			return;
		// Drain the last owner's epochs to the queue first. Do it before taking the anchors' lock, since a pass recorded there may take it.
		RenderGraphRuntime::Get().DrainSubmissions("render ownership moved", true);
		// Under the mutex so no claim lands inside another thread's run or a main-thread Register.
		auto lock = Guard();
		const DWORD previous = Owner();
		if (previous == self)
			return;
		renderOwner.store(self, std::memory_order_release);
		const auto changes = ownerChanges.fetch_add(1, std::memory_order_acq_rel) + 1;
		RenderGraphRuntime::Get().MoveOwnerThread();
		// A stage the last owner opened and did not commit keeps its staging run's write window; it moves with ownership.
		auto& state = Anchors();
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.stagingWindow[d])
				org::LatchBlock::TransferWrites(state.stagingRun[d].lease);
		if (changes <= 32 || changes % 1000 == 0)
			logger::info("[ORG] render ownership: thread {} begins a frame and takes it from thread {} (change {})", self, previous, changes);
	}

	std::uint64_t RenderOwnerChanges()
	{
		return ownerChanges.load(std::memory_order_acquire);
	}
}
