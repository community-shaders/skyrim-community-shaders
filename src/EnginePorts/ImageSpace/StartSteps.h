#pragma once

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/DisplacementSlots.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief What the start steps' registration is a function of (StepGroup). */
	struct StartKey
	{
		std::uint32_t displacementSize = 0;
		std::uint32_t effects = 0, states = 0;
		Frame::Vars::Extent2D display{};  // the underwater mask is display-sized
		friend bool operator==(const StartKey&, const StartKey&) = default;
	};

	using StartBuild = StepBuild<StartKey, 1>;

	/**
	* @brief The displacement's passes run in slots, one after another. A slot has a texture offset, a ripple and a heightmap pass, in that order,
	* which write its texture of the pair and read the other. The slots alternate, so any sequence of steps finds its passes in order.
	* A heightmap step is 25 ms of play, so an update needs a few. What does not fit waits for the next render.
	*/
	inline constexpr std::uint32_t kDisplacementSlots = 16;
	constexpr std::int32_t DisplacementSlotTarget(std::uint32_t a_slot)
	{
		return static_cast<std::int32_t>(SlotWritesSecond(a_slot) ? RE::RENDER_TARGET::kWATER_DISPLACEMENT_SWAP : RE::RENDER_TARGET::kWATER_DISPLACEMENT);
	}

	enum class StartOutcome : std::uint8_t
	{
		Staged,
		Waits,    // no pass for it yet
		Dropped,  // a tap error says why
	};

	struct StartSteps
	{
		StepGroup<StartBuild> group;
		bool maskDrawn = false;  // the underwater mask was drawn and not cleared (NativePost)
	};

	StartSteps& Start();

	/** @brief Setup. */
	void DeclareStartSteps();

	/** @brief Stages the step of a_key. a_quads is the number of ripples its one draw has. A step without a pass in the frame's build waits. */
	StartOutcome TakeStartStep(const StepKey& a_key, const StepInput& a_input, std::uint32_t a_quads = 1);
}
