#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	class ViewPointContext;

	/** @brief The engine points a view's work runs at while DCLF runs: on the render thread, except FrameStartGame. */
	enum class ViewPoint : std::uint8_t
	{
		FrameStartBeforeCoverage,  // the render half's frame start, before coverage is decided
		FrameStartAfterTreeLod,    // the render half's frame start, after the draw families decide and before FrameValues::Kick
		DepthCommitted,            // inside the depth commit, before its epoch is submitted, or after the depth epoch if it did not commit
		DepthSubmitted,            // after the depth epoch was submitted, for views with an epoch of their own there
		FrameStartGame,            // the game half's frame start (engine reads; values go to the render half in a ticket part)
		EpochBefore,               // before a view's epoch of its own (not a hosted one) is submitted: that view's work alone
		EpochCommit,               // inside that epoch's commit, whose run is CurrentRun: that view's work alone
		Count,
	};
}
