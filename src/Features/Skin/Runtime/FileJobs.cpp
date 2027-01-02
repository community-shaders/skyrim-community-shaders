#include "FileJobs.h"

namespace SkinFiles
{
	namespace
	{
		std::atomic<std::uint64_t> finishedLoads{ 0 };
	}

	Util::FileLane& Lane()
	{
		static auto* lane = new Util::FileLane("Advanced Skin files");
		return *lane;
	}

	std::uint64_t FinishedLoads() { return finishedLoads.load(std::memory_order_acquire); }
	void NoteFinishedLoad() { finishedLoads.fetch_add(1, std::memory_order_acq_rel); }
}
