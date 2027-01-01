#include "SceneRenderer/Render/ScenePost.h"

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Snapshot/Holders.h"

#include <ORGModuleServices/Async/LatestSlot.h>

#include <atomic>
#include <memory>

namespace SceneRenderer::ScenePost
{
	namespace
	{
		struct State
		{
			// A replaced scene is released on the poster's thread.
			org::async::LatestSlot<Fragment> posted;
			// The newest serial taken, by a render's Begin or a world's end on another thread.
			std::atomic<std::uint64_t> taken{ 0 };
		};

		/** @brief Never destroyed: a ticket can retire during process teardown. */
		State& Get()
		{
			static auto* state = new State;
			return *state;
		}

		bool Ended(const Fragment& a_scene)
		{
			return !::Snapshot::Holders::Current(IndirectDraws::WorldOf(a_scene.value));
		}
	}

	void Post(Fragment a_scene)
	{
		auto& slot = Get().posted;
		// Read before the post, which another thread may take and free at once.
		const std::uint64_t world = IndirectDraws::WorldOf(a_scene.value);
		auto posting = std::make_unique<Fragment>(std::move(a_scene));
		auto* const mine = posting.get();
		slot.Post(std::move(posting));
		// Posted, then checked: a world's end that came first is seen here, and one that comes later takes the scene. There is one poster, so
		// only its own scene is taken back.
		if (::Snapshot::Holders::Current(world))
			return;
		if (Fragment* expected = mine; slot.slot.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel))
			FrameDriver::Get().PassOver(std::move(*std::unique_ptr<Fragment>(mine)));
	}

	std::optional<Fragment> Take()
	{
		auto posted = Get().posted.Take();
		std::optional<Fragment> taken = posted ? std::optional<Fragment>(std::move(*posted)) : std::nullopt;
		(void)PassOverStale(taken);
		return taken;
	}

	bool PassOverEnded(std::optional<Fragment>& a_scene)
	{
		if (!a_scene || !Ended(*a_scene))
			return false;
		auto ended = std::move(*a_scene);
		a_scene.reset();
		FrameDriver::Get().PassOver(std::move(ended));
		return true;
	}

	bool PassOverStale(std::optional<Fragment>& a_scene)
	{
		if (PassOverEnded(a_scene))
			return true;
		// A failed feature's posts have no serial.
		if (!a_scene || !a_scene->serial || a_scene->serial > NewestTaken())
			return false;
		auto superseded = std::move(*a_scene);
		a_scene.reset();
		FrameDriver::Get().PassOver(std::move(superseded));
		return true;
	}

	void Return(Fragment a_scene)
	{
		auto& state = Get();
		if (a_scene.serial <= NewestTaken())
			return;
		auto scene = std::make_unique<Fragment>(std::move(a_scene));
		Fragment* empty = nullptr;
		if (state.posted.slot.compare_exchange_strong(empty, scene.get(), std::memory_order_acq_rel))
			(void)scene.release();
	}

	void NoteTaken(std::uint64_t a_serial)
	{
		auto& taken = Get().taken;
		for (std::uint64_t seen = taken.load(std::memory_order_acquire); a_serial > seen && !taken.compare_exchange_weak(seen, a_serial, std::memory_order_seq_cst);) {
		}
	}

	std::uint64_t NewestTaken()
	{
		return Get().taken.load(std::memory_order_seq_cst);
	}

	bool Posted()
	{
		return Get().posted.slot.load(std::memory_order_acquire) != nullptr;
	}
}
