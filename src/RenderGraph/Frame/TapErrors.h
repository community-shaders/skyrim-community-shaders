#pragma once

#include "RenderGraph/Frame/FrameDescription.h"

#include <cstdint>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

/** @brief Tap errors: mismatches between the frame's schedule and what the engine does. */
namespace RenderGraph::Frame::Driver
{
	/** @brief Described in kTapErrors (TapErrors.cpp), in this order. */
	enum class TapError : std::uint8_t
	{
		NotDeclared,
		Repeated,
		NotInDescription,
		Missing,
		SlotMismatch,
		StaleRecording,
		HostMissing,
		LostToBuild,
		InstanceNotDeclared,
		NoPass,
		Refused,
		Untappable,
		Starved,
		Unbacked,
		NotExecuted,
		OwnEpoch,
		MissedSettingsWriter,
		OutsideAdoption,
		ClientInputChanged,
		LateChange,
		EngineDraw,
		EngineWork,
		Uncovered,
		SceneMismatch,
		DrawInputs,
		Untaken,
		Count
	};

	/** @brief "native Vulkan mode" or "native D3D12 mode". Any thread. */
	const char* ModeName();

	/** @brief "RenderGraph/FrameAnchors.cpp:1985": the path from src/ on, and the line. Any thread. */
	std::string SiteOf(const std::source_location& a_where);

	/**
	* @brief The one place a mismatch between the schedule and the engine is handled. With MismatchFatal it stops the game. Otherwise it
	* counts the error, logs the first of each kind and raises a warning, and the caller draws nothing.
	*/
	void NoteTapError(TapError a_error, SegmentId a_segment, std::string_view a_what, const std::source_location& a_where = std::source_location::current());

	/** @brief GPU work reached an engine target with no memory. Any thread. */
	void NoteUnbackedUse(std::string_view a_target, std::string_view a_what, const std::source_location& a_where = std::source_location::current());

	/** @brief Shows a warning in the menu until the game exits, for a rule violation in builds where MismatchFatal is false. Any thread. */
	void RaiseViolationWarning(std::string_view a_kind);

	/** @brief This session's, in the order they first happened. Any thread. */
	std::vector<std::string> ViolationWarnings();

	/** @brief Whether a mismatch stops the game: in builds with CS_STOP_ON_MISMATCH (Dev-Fast and Debug), or by CS_ORG_MISMATCH_FATAL. */
	bool MismatchFatal();

	/** @brief The frame that errors name from here on. */
	void SetTapErrorFrame(const Description& a_frame);
}
