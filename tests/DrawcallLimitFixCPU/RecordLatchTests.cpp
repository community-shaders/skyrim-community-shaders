// The latch a late recording waits on: it opens after the last arrival, runs each waiter once, and a frame that is let go opens it early
// while culls still arrive.
#include "Check.h"
#include "SceneRenderer/Render/Direct/RecordLatch.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using SceneRenderer::Direct::detail::RecordLatch;

namespace
{
	void OneThread()
	{
		RecordLatch latch;
		int ran = 0;
		latch.Expect(2);
		latch.Then([&] { ++ran; });
		latch.Then([&] { ++ran; });
		latch.Arrive();
		latch.Arrive();
		CHECK(ran == 0);
		latch.Arrive();  // the two expected and the one it starts with
		CHECK(ran == 2);
		latch.Then([&] { ++ran; });
		CHECK(ran == 3);
		// Late arrivals and a second opening do nothing.
		latch.Arrive();
		latch.Expect(1);
		latch.Open();
		CHECK(ran == 3);
	}

	void OpenedEarly()
	{
		RecordLatch latch;
		int ran = 0;
		latch.Expect(5);
		latch.Then([&] {
			++ran;
			// A waiter may use the latch it waited on.
			latch.Then([&] { ++ran; });
			latch.Arrive();
		});
		latch.Open();
		CHECK(ran == 2);
	}

	/** @brief A run's latch behind its views' latches, as ArmRecordable chains them, with one thread per view and one that waits. */
	void Chained(bool a_letGo)
	{
		constexpr std::uint32_t kViews = 3, kCulls = 8;
		for (int round = 0; round < 500; ++round) {
			auto run = std::make_shared<RecordLatch>();
			std::vector<std::shared_ptr<RecordLatch>> views;
			std::atomic<std::uint32_t> arrived{ 0 }, ran{ 0 }, early{ 0 };
			for (std::uint32_t v = 0; v < kViews; ++v) {
				views.push_back(std::make_shared<RecordLatch>());
				views.back()->Expect(kCulls);
			}
			std::vector<std::thread> threads;
			for (std::uint32_t v = 0; v < kViews; ++v)
				threads.emplace_back([&, v] {
					for (std::uint32_t cull = 0; cull <= kCulls; ++cull) {
						arrived.fetch_add(1);
						views[v]->Arrive();
					}
				});
			threads.emplace_back([&] {
				run->Then([&] {
					early.fetch_add(arrived.load() != kViews * (kCulls + 1) ? 1u : 0u);
					ran.fetch_add(1);
				});
			});
			for (auto& view : views) {
				run->Expect(1);
				view->Then([run] { run->Arrive(); });
			}
			run->Arrive();
			if (a_letGo) {
				for (auto& view : views)
					view->Open();
				run->Open();
			}
			for (auto& thread : threads)
				thread.join();
			CHECK(ran.load() == 1);
			CHECK(a_letGo || early.load() == 0);
		}
	}
}

int main()
{
	OneThread();
	OpenedEarly();
	Chained(false);
	Chained(true);
	std::printf("The record latch opens once, and after the last arrival\n");
}
