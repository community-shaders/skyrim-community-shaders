#pragma once

#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief The most heightmap steps one water update can run (ImageSpaceEffectWaterDisplacement's Render, SE 0x141303da0,
	* AE 0x1414ef370). The update adds the frame's game delta to its clock, then steps while the clock is more than one step
	* ahead of the steps. So it carries at most one step into a frame and runs at most ceil(delta / step) steps.
	* The delta comes from BSTimer::Update (66987 / 68244), the same on SE and AE:
	* - each sample is the fixed step in fixed mode (iFPSClamp), else the frame's time, set to 1/6 s past 166.7 ms;
	* - with bCompensateUnstableFrameTime (on by default), the delta is the mean of the last samples without the smallest,
	*   and without the largest clamped to 0.05 s. With all samples at the largest value s, that is ((n - 1) s - min(s, 0.05)) / (n - 2);
	* - the global time multiplier then scales it.
	* One step more covers the float rounding of the update's clock.
	*/
	std::uint32_t HeightmapStepBound();

	/** @brief What the start steps' registration is a function of. Its client is declared on these variables (Frame/Declare.h). */
	struct StartKey
	{
		std::uint32_t displacementSize = 0, flowCopySize = 0;
		std::uint64_t flowMap = 0;
		std::uint32_t effects = 0, states = 0;
		std::uint32_t heightmaps = 0;
		Frame::Vars::Extent2D display{};  // the underwater mask is display-sized
		friend bool operator==(const StartKey&, const StartKey&) = default;
	};

	/** @brief The start steps' build for a key. */
	struct StartBuild : StepBuild<StartKey, 1>
	{
		std::uint32_t displacementSize = 0, flowSize = 0;
		std::uint16_t heightmapInstances = 0;  // per target, from the key
	};

	struct StartSteps
	{
		StepGroup<StartBuild> group;
		// The target the next step writes, whether the pair swapped after the ripples, and each step's count so far.
		WorldScope scope = WorldScope::None;
		std::int32_t target = -1;
		bool swapped = false;
		std::uint16_t ripples = 0, heightmaps = 0, flows = 0, masks = 0;
		std::uint64_t frame = UINT64_MAX;
	};

	StartSteps& Start();

	/** @brief Setup. The start client, declared on the engine's ImageSpace shape and the display size. */
	void DeclareStartSteps();

	WorldScope StartStepScope();

	/**
	* @brief Stages the step's constants, matched by effect, the current target and the instance number, in the build the frame runs.
	* A step past the build's instances, or with no pass, is a mismatch unless the engine draws for newer variables.
	*/
	bool TakeStartStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/** @brief The water update (31385 / 32176). */
	struct WaterUpdateGuard
	{
		WaterUpdateGuard() : active(IS().on && Start().group.Registered() && FrameAnchors::IsRenderOwner())
		{
			if (!active)
				return;
			auto& start = Start();
			start.scope = WorldScope::WaterDisplacement;
			start.target = -1;  // the update may reset the pair before it renders
			start.swapped = false;
			start.ripples = 0;
			start.heightmaps = 0;
		}
		~WaterUpdateGuard()
		{
			if (active)
				Start().scope = WorldScope::None;
		}
		bool active = false;
	};

	/** @brief Each dispatch is the frame's next flow copy instance. */
	struct FlowCopyGuard
	{
		explicit FlowCopyGuard(bool a_flowCopy) : active(a_flowCopy && IS().on && Start().group.Registered() && FrameAnchors::IsRenderOwner())
		{
			if (active) {
				previous = Start().scope;
				Start().scope = WorldScope::FlowCopy;
			}
		}
		~FlowCopyGuard()
		{
			if (active)
				Start().scope = previous;
		}
		bool active = false;
		WorldScope previous = WorldScope::None;
	};
}
