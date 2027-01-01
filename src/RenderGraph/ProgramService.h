#pragma once

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RasterProgram.h"

#include <ORGModuleServices/Programs/ProgramService.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

/**
 * @brief CS's program service. Every graph program is built here on CS's executor, never on the render thread, and a failed build is
 * fatal. Declare a program keyed on variables with Frame::DeclareProgram or Frame::ProgramSet, and Queue a fixed one at setup. A
 * revision starts only once its programs are built.
 */
namespace RenderGraph::Programs
{
	/** @brief Render owner, once, before any program loads. Gives OMS's programs CS's shader folder, compiler, defines and pipeline pins. */
	void InstallEnvironment();

	/** @brief Render thread, since CS's common defines read State. */
	inline void ResolveDefines(RasterProgram::Desc& a_desc) { org::services::ResolveProgramDefines(a_desc); }
	inline void ResolveDefines(ComputeProgram::Desc& a_desc) { org::services::ResolveProgramDefines(a_desc); }

	/** @brief For the logs. */
	inline std::string Label(const RasterProgram::Desc& a_desc) { return org::services::ProgramLabel(a_desc); }
	inline std::string Label(const ComputeProgram::Desc& a_desc) { return org::services::ProgramLabel(a_desc); }

	/** @brief Made on first use and never destroyed; Stop stops it before the device goes. */
	org::services::ProgramService& Service();

	/** @brief Builds a_desc on the calling thread, for build functions on the programs pool. Null when it failed. */
	inline std::shared_ptr<const RasterProgram> Load(const RasterProgram::Desc& a_desc) { return Service().Load(a_desc); }
	inline std::shared_ptr<const ComputeProgram> Load(const ComputeProgram::Desc& a_desc) { return Service().Load(a_desc); }

	/** @brief Whether the graph runs, with a device and a compiler. */
	bool Available();

	/** @brief Drops queued builds. Teardown only, before the device goes. */
	void Stop();

	/** @brief Any thread. The unfinished builds, for the overlay's progress bar. */
	std::uint32_t PendingBuilds();

	/** @brief A program queued at setup. Get is fatal before the build is done, so call it only in passes and client make functions. */
	template <class P>
	using Fixed = org::services::FixedProgram<P>;

	/** @brief Render thread, at setup. a_owner names the feature in the logs. An empty handle without the graph. */
	inline Fixed<RasterProgram> Queue(std::string_view a_owner, RasterProgram::Desc a_desc) { return Service().Queue(a_owner, std::move(a_desc)); }
	inline Fixed<ComputeProgram> Queue(std::string_view a_owner, ComputeProgram::Desc a_desc) { return Service().Queue(a_owner, std::move(a_desc)); }

	/** @brief Render thread. Fatal when a build failed. True when no gating build is in flight, so that a revision may start. */
	inline bool Collect() { return Service().Collect(); }

	/** @brief Render thread, once at the end of CS's setup. Waits for the setup batch. Fatal when a build failed. */
	inline void JoinSetup(std::string_view a_point) { Service().JoinSetup(a_point); }
}
