#pragma once

#include "RenderGraph/Frame/RevisionRecordings.h"

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace org::services
{
	class VariableSnapshot;
}

namespace GraphResources
{
	class Resource;
}

/** @brief The revision coordinator's side of the declarations. Revision.cpp calls it on the render thread. */
namespace RenderGraph::Frame::Declarations
{
	/** @brief Takes a declared resource's next extent, a buffer's element count first. a_renew asks for a new version even at the same one. */
	using ExtentFn = std::function<void(GraphResources::Resource&, const std::array<unsigned int, 3>&, bool a_renew)>;

	/**
	* @brief When a revision starts: evaluates every declaration that is new, invalidated or has a changed dependency. Returns the stage
	* builds the revision must install for the clients registered here.
	*/
	std::vector<FrameAnchors::StageBuildNeed> Evaluate(const org::services::VariableSnapshot& a_values, const ExtentFn& a_extents);

	/**
	* @brief Before a revision starts: starts the builds of programs that a_values need. True when all are built. Never waits. Fatal when a
	* build failed.
	*/
	bool ProgramsReady(const org::services::VariableSnapshot& a_values);

	/** @brief After ProgramsReady: runs the start checks (DeclareStartCheck) that need it. True when all pass. Never waits. */
	bool ClientsReady(const org::services::VariableSnapshot& a_values);

	/** @brief At setup's build point: builds the declared programs for a_values and waits for them. Fatal when one failed. */
	void JoinProgramsAtSetup(const org::services::VariableSnapshot& a_values);

	/** @brief At setup's build point, after Evaluate: the setup build holds these clients, so their states are adopted now. Returns how many. */
	std::size_t AdoptAtSetup();

	/** @brief At the end of every Begin: the adopted values' programs become the ones the frame reads. */
	void NoteBegin();
}
