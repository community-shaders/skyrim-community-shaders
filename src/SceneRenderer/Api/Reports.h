#pragma once

// A feature's lines in DCLF's periodic report, and its part of a diagnostic capture's census.

#include "SceneRenderer/Api/CoordinatorComponents.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace SceneRenderer::Api
{
	/** @brief When a feature's lines are asked for. Lines at one point run in registration order. */
	enum class ReportPoint : std::uint8_t
	{
		// Render thread, on report frames. Set text.
		Frame,
		// Scene lane, on the coordinator's reports. Set component and componentText.
		Coordinator,
		// Scene lane, for a diagnostic capture. One JSON document per registration. Set component and componentText.
	};

	/** @brief The text of a report is whole lines, each with its line end. */
	struct ReportLines
	{
		std::string_view name;
		ReportPoint point = ReportPoint::Frame;
		// Also in reports without full statistics (CS_DCLF_STATS or a capture).
		bool always = false;
		void (*text)(std::string& a_text) = nullptr;
		CoordinatorComponentId component;
		void (*componentText)(const CoordinatorComponentContext& a_context, std::string& a_text) = nullptr;
	};
}
