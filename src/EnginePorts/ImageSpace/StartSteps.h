#pragma once

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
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
		std::uint32_t slots = 0;  // displacement slots (DisplacementSlotTarget)
		Frame::Vars::Extent2D display{};  // the underwater mask is display-sized
		friend bool operator==(const StartKey&, const StartKey&) = default;
	};

	/** @brief The start steps' build for a key. */
	struct StartBuild : StepBuild<StartKey, 1>
	{
		std::uint32_t displacementSize = 0, flowSize = 0;
	};

	/**
	* @brief The displacement's passes run in slots, one after another. A slot has a texture offset pass, a ripple pass and a heightmap
	* pass, in that order, all into the slot's texture of the pair, and reads the other one. The slots alternate between the two, so
	* any sequence of steps, each reading what the one before it wrote, finds its passes in order.
	*/
	constexpr std::int32_t DisplacementSlotTarget(std::uint32_t a_slot)
	{
		return static_cast<std::int32_t>(a_slot % 2 == 0 ? RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP : RE::RENDER_TARGET::kWATER_DISPLACEMENT);
	}

	/** @brief What became of the step TakeStartStep was called for. */
	enum class StartOutcome : std::uint8_t
	{
		Staged,
		Waits,    // the build the frame runs has no pass for it yet
		Dropped,  // it can't be drawn (a tap error says why)
	};

	struct StartSteps
	{
		StepGroup<StartBuild> group;
		WorldScope scope = WorldScope::None;
		std::uint32_t slot = 0;   // the displacement step's, set before TakeStartStep
		std::uint32_t quads = 1;  // the ripples a displacement step's one draw makes, set with it
		StartOutcome outcome = StartOutcome::Waits;
		bool maskDrawn = false;  // the underwater mask holds a draw the post chain has not cleared (NativePost)
		std::uint16_t flows = 0, masks = 0;  // each step's count in the frame so far
		std::uint64_t frame = UINT64_MAX;
	};

	StartSteps& Start();

	/** @brief Setup. The start client, declared on the engine's ImageSpace shape and the display size. */
	void DeclareStartSteps();

	WorldScope StartStepScope();

	/**
	* @brief Stages the step's constants, matched by effect and by its displacement slot or instance number, in the build the frame runs.
	* A step past the build's instances, or with no pass, is a mismatch unless the engine draws for newer variables. StartSteps::outcome
	* says what became of it.
	*/
	bool TakeStartStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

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
