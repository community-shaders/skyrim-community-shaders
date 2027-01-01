#include "FileLane.h"

#include "Utils/ComScope.h"

namespace Util
{
	namespace
	{
		std::atomic<std::uint32_t> unfinishedSaves{ 0 };
	}

	FileLane::FileLane(std::string_view a_name) :
		lane({ std::string(a_name), RenderGraph::Frame::Executor::Streaming }, [](std::function<void()>& a_job) {
			const ComScope com;  // for WIC
			a_job();
		})
	{}

	FileLane& MenuFiles()
	{
		static auto* lane = new FileLane("menu files");
		return *lane;
	}

	void FileLane::Post(std::function<void()> a_job)
	{
		lane.Post(std::move(a_job));
	}

	void FileLane::PostSave(std::function<void()> a_job)
	{
		unfinishedSaves.fetch_add(1, std::memory_order_acq_rel);
		Post([job = std::move(a_job)] {
			job();
			unfinishedSaves.fetch_sub(1, std::memory_order_acq_rel);
			unfinishedSaves.notify_all();
		});
	}

	void FileLane::FinishSaves()
	{
		auto left = unfinishedSaves.load(std::memory_order_acquire);
		if (!left)
			return;
		logger::info("Waiting for {} file(s) being saved.", left);
		for (; left; left = unfinishedSaves.load(std::memory_order_acquire))
			unfinishedSaves.wait(left, std::memory_order_acquire);
	}
}
