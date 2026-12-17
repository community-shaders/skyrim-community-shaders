#pragma once

#include <cstdint>

/**
 * @brief The one video memory target: how much of the driver's budget this process uses at most.
 *
 * VRAM Budget's threshold sets it. Cell unloading (Features/VRAMBudget), texture streaming (TextureStreaming/Streamer), the
 * empty-block trim (Vram/BlockTrim), the mover on ORG's shared blocks (RenderGraphRuntimeFrame.cpp) and DXVK's defragmentation all
 * read it here. With a target each, the one with the lowest does all the work: windows that fill their room up to a higher share
 * of the budget have cells unloaded for as long as the game runs.
 *
 * Each acts once use is above Limit() and works towards Aim(), a little lower, so use that sits at the target does not start and
 * stop them.
 */
namespace Vram::Target
{
	/** @brief Without VRAM Budget (off, or not installed). Its setting's default too. */
	inline constexpr float kDefaultPercent = 80.0f;
	/** @brief The highest target. Beyond this share, what the frame allocates next no longer fits the budget. */
	inline constexpr float kHighestPercent = 92.0f;
	/** @brief How far under the target Aim() is. */
	inline constexpr float kMarginPercent = 2.0f;

	/** @brief Sets the target, in percent of the budget; at most kHighestPercent applies. Any thread. */
	void SetPercent(float a_percent);
	float Percent();

	/** @brief The budget the target is a share of: the driver's, or a test's if that is smaller. 0 stays 0. Any thread. */
	std::uint64_t Budget(std::uint64_t a_driverBudget);
	/** @brief The most this process may use, in bytes, given the driver's budget. Any thread. */
	std::uint64_t Limit(std::uint64_t a_driverBudget);
	/** @brief What over-target use is brought down to. Any thread. */
	std::uint64_t Aim(std::uint64_t a_driverBudget);
	/** @brief kHighestPercent of the budget, in bytes. Any thread. */
	std::uint64_t Highest(std::uint64_t a_driverBudget);

	/**
	 * @brief For tests: a budget in MiB for every reader of the target, so a run that uses little memory reaches it. It only lowers
	 * the driver's, and 0 removes it. CS_VRAM_BUDGET_MIB sets it from the start. Any thread.
	 */
	void SetTestBudget(std::uint64_t a_mib);

	/**
	 * @brief The memory that unloading cells is about to free, until it is measured. Texture streaming leaves it out of what
	 * is not its own, or it would give up detail for an excess that is already being dealt with. Any thread.
	 */
	void SetReleasing(std::uint64_t a_bytes);
	std::uint64_t Releasing();

	/**
	 * @brief Video memory already released and waiting in BasicRHI's deferred free queue (Native/FreeSlice.h). The driver still
	 * counts it as used until the render thread frees it, soon. Cell unloading, texture streaming and the block trim leave it out
	 * of the use they compare with the target. Any thread.
	 */
	void SetPendingFrees(std::uint64_t a_bytes);
	std::uint64_t PendingFrees();

	/** @brief Notes the process's use and returns whether it is over the target: from above Limit() until at or under Aim(). Render owner. */
	bool Follow(std::uint64_t a_usage, std::uint64_t a_driverBudget);
	/** @brief Follow's last answer. Any thread. */
	bool Over();
}
