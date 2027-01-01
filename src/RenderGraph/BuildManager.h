#pragma once

// The graph host's structural builds, off the render thread. A request (Builds::Ask) is kept until the frame's adoption point. At each
// frame boundary the render thread stages finished builds and hands the next requests to the build thread. They wait for a frame
// revision or a fragment adoption, which attaches them with their recordings. The old graph runs until then.

#include <ORGModuleServices/Host/BuildRequests.h>
#include <ORGModuleServices/StagedBuilds.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace RenderGraph
{
	using BuildManager = org::services::StagedBuilds;

	/** @brief Adds what CS gives every build: the preparation lane, the boundary check, the recipe trace, the world window and the log. */
	std::unique_ptr<BuildManager> MakeBuildManager(BuildManager::Desc a_desc);

	/** @brief No-ops while the graph is inactive. Use these instead of the host's RequestRebuild. */
	namespace Builds
	{
		/** @brief A structural request inside the frame, outside the adoption point, is a late change (Frame/BoundaryCheck.h). */
		using Wanted = org::services::host::BuildRequests::Wanted;

		/** @brief Any thread. Asks for graph builds. Made at once before the first present and inside the adoption point, otherwise at the next one. */
		void Ask(Wanted a_wanted, std::string_view a_why, const std::source_location& a_where = std::source_location::current());
		/** @brief Render owner, inside the adoption point: makes every request Ask kept. */
		void IssueAdoptionRequests();

		/** @brief Owner thread. Whether the first present was made. From then on every build is staged. */
		bool Steady();

		/**
		 * @brief Inside an extension's build: runs a_attached at the graph's attach, or a_failed. Neither runs if the build is dropped. False
		 * outside a managed build, where the caller applies its change at once.
		 */
		bool Defer(std::function<void()> a_attached, std::function<void(const std::string&)> a_failed = {});
		/** @brief The same when the graph is staged, before its attach. */
		bool DeferStaged(std::function<void()> a_staged);
		/** @brief Inside an extension's build: BuildManager::SetBuildInput's value for it. Null elsewhere. Read it once. */
		std::shared_ptr<const void> Input();
	}
}
