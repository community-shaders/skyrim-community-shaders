#pragma once

#include "RenderGraph/Frame/Variables.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/** @brief The revision coordinator's side of the frame-wide variables. Render thread. */
namespace RenderGraph::Frame::Vars::Lane
{
	/** @brief The newest values. The same snapshot while nothing changed since the last call. */
	std::shared_ptr<const org::services::VariableSnapshot> Take();

	/** @brief Null before the first adoption. */
	const std::shared_ptr<const org::services::VariableSnapshot>& Adopted();

	/** @brief Inside the adoption point. Publishes the settings' adopted values, then runs the listeners of every row that changed. */
	void Adopt(std::shared_ptr<const org::services::VariableSnapshot> a_snapshot);

	/** @brief The variables a_newer changed since a_older, or without that, those written at least once. */
	std::vector<std::uint32_t> ChangedVariables(const org::services::VariableSnapshot& a_newer, const org::services::VariableSnapshot* a_older);

	/** @brief Comma separated. Without a_older, that these are the first values. */
	std::string ChangedNames(const org::services::VariableSnapshot& a_newer, const org::services::VariableSnapshot* a_older);
}
