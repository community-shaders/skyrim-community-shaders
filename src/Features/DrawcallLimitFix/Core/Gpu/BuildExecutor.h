#pragma once

// Executors for DCLF's pipeline work: a width-limited pump for compiles and builds, and the pipeline lane's serialized drain.
// Callable from any thread.

#include <array>
#include <cstdint>
#include <functional>
#include <memory>

namespace DCLF
{
	/** @brief What a build task is. Queued stages run first, then pipeline builds, then background builds. */
	enum class BuildKind : std::uint8_t
	{
		Stage,       // a shader stage: a disk cache lookup, else a compile
		Pipeline,    // a pipeline build from ready stages
		Background,  // a build nothing waits for yet: the startup pipeline step's, until play asks for it (BackgroundBuild)
	};
	inline constexpr std::size_t kBuildKinds = 3;

	/**
	 * @brief The executor shader compiles and pipeline builds run on. Tasks queue without bound. Stages and pipeline builds run
	 * on the preparation pool, at most BuildWidth() at once, because a compile can block in DXC for seconds and the frame's jobs
	 * need the other workers. Every kind also runs on the scheduler's Background jobs, as many at once as it allows less the
	 * frame-critical jobs' workers: every worker while no world frame renders, while a load hold keeps the world off screen and
	 * while play's builds are queued (GetForegroundBuildProgress), else a quarter of them. Nothing waits for these tasks. A stale
	 * result is ignored by its generation.
	 */
	std::function<bool(std::function<void()>)> BuildSubmitter(BuildKind a_kind = BuildKind::Pipeline);

	/**
	 * @brief A build queued as BuildKind::Background. Promote queues it again as BuildKind::Pipeline, for when play asks for it. It runs
	 * once, from whichever queue reaches it first. Any thread.
	 */
	class BackgroundBuild
	{
	public:
		void Promote();

	private:
		friend std::function<bool(std::function<void()>)> BackgroundSubmitter(std::shared_ptr<BackgroundBuild> a_handle);
		struct State;
		std::shared_ptr<State> state;
	};

	/** @brief A submitter whose task queues as BuildKind::Background, or as BuildKind::Pipeline once a_handle was promoted. */
	std::function<bool(std::function<void()>)> BackgroundSubmitter(std::shared_ptr<BackgroundBuild> a_handle);

	/** @brief CS_DCLF_STATS: the pump's tasks since the last call, by BuildKind. Times in ms. */
	struct BuildPumpStats
	{
		struct Spread
		{
			float p50 = 0, p95 = 0, max = 0, total = 0;
		};
		struct Kind
		{
			std::uint32_t tasks = 0;
			Spread wait;  // queued until a runner took it
			Spread run;
		};
		std::array<Kind, kBuildKinds> kinds;
		std::uint32_t deepest = 0;  // the most tasks queued at once
		std::uint32_t peakRunning = 0;  // the most tasks running at once
		unsigned width = 0;            // foreground runners allowed now
		unsigned backgroundWidth = 0;  // background runners allowed now
	};
	BuildPumpStats TakeBuildPumpStats();

	/** @brief How many foreground builds run at once. Half the preparation workers, at least one. */
	unsigned BuildWidth();

	/** @brief Any thread. The time every pump task ran so far, summed over the threads that ran them. */
	std::uint64_t BuildPumpBusyNanoseconds();

	/**
	 * @brief Play's builds: the shader stages and pipeline builds something waits for (every kind but BuildKind::Background). A batch
	 * starts when one is queued with none in flight and ends when the last finishes. total and finished count the batch's tasks.
	 */
	struct ForegroundBuildProgress
	{
		bool active = false;   // tasks queued or running
		std::uint64_t total = 0;
		std::uint64_t finished = 0;
		double seconds = 0.0;  // since the batch started
	};
	/** @brief Any thread. Read relaxed: the counts can lag each other by a task. */
	ForegroundBuildProgress GetForegroundBuildProgress();

	/**
	 * @brief Sets the pipeline lane's drain, run one pass at a time on the coordinator. Wakes coalesce, and a wake during a pass
	 * makes another pass. A wake before this is set runs an empty pass and its work waits for the next one.
	 */
	void SetPipelineLaneDrain(void (*a_drain)());
	void WakePipelineLane();
}
