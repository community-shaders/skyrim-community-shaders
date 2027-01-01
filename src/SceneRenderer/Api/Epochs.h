#pragma once

// Types for the frame schedule in Schedule/Frame.cpp.

#include <cstdint>
#include <span>
#include <string_view>

namespace SceneRenderer::Api
{
	enum class EpochShape : std::uint8_t
	{
		Main,
		Shadow,
		View,
	};

	enum class MainShape : std::uint32_t
	{
		Depth,
		Colour,
	};

	/** @brief An epoch and its pass keys in order. Its index in the schedule is its index in the scene revisions. */
	struct EpochDef
	{
		std::string_view id;        // "main.depth", ...
		std::string_view label;     // name in reports
		std::uint32_t segment = 0;  // RenderGraphRuntime::Segment value
		EpochShape shape = EpochShape::Main;
		// Main uses MainShape, Shadow uses 0. View uses viewSet instead.
		std::uint32_t shapeIndex = 0;
		// View only: the view set's shape name (ViewShape::name), resolved to its set at install.
		std::string_view viewSet;
		std::string_view sharesWith;  // the epoch whose shape this one records against, or empty for its own
		bool claims = false;          // the frame's claims need this epoch's recordings
		// An earlier Main epoch that runs this epoch's passes, listed there as "<id>/<key>", such as the reflection's faces in the depth
		// epoch. A hosted epoch has no segment, recording or submission of its own.
		std::string_view hostedBy;
		std::span<const std::string_view> passes;
	};
	inline constexpr char kHostedKey = '/';
}
