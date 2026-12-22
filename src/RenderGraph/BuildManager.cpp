#include "RenderGraph/BuildManager.h"

#include "Diagnostics/History/History.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/CensusWindow.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>

#include <memory>
#include <utility>

namespace RenderGraph
{
	namespace
	{
		/** @brief Tells the frame boundary census of the build manager's polls, attaches and refusals. */
		class BoundaryObserver final : public org::services::BuildObserver
		{
		public:
			void InPoll(std::string_view a_point, void (*a_body)(void*), void* a_context) override
			{
				const Frame::Boundary::Caller caller(a_point);
				a_body(a_context);
			}

			void Attached(std::string_view a_epoch) override
			{
				Frame::Boundary::NoteAttach(a_epoch);
				Diagnostics::History::Note(Diagnostics::History::Kind::Build, "attached", a_epoch);
			}

			void Refused(org::services::BuildRefusalSite a_site, std::string_view a_reason) override
			{
				Frame::Boundary::NoteRefusal(SiteName(a_site), a_reason);
				Diagnostics::History::Note(Diagnostics::History::Kind::Build, "refused", fmt::format("{}: {}", SiteName(a_site), a_reason));
			}

		private:
			static std::string_view SiteName(org::services::BuildRefusalSite a_site)
			{
				switch (a_site) {
				case org::services::BuildRefusalSite::Staging:
					return "staging";
				case org::services::BuildRefusalSite::Attach:
					return "attach";
				case org::services::BuildRefusalSite::StagedSet:
					break;
				}
				return "revision";
			}
		};

		// The build manager's latch. It asks for the state until it holds, at a frame's end on the owner thread.
		bool steadyBuilds = false;

		BoundaryObserver& Observer()
		{
			static BoundaryObserver observer;
			return observer;
		}
	}

	std::unique_ptr<BuildManager> MakeBuildManager(BuildManager::Desc a_desc)
	{
		// One build at a time, in request order, on the shared executor's preparation pool.
		a_desc.scheduler = &Frame::SharedExecutor();
		a_desc.lane = Frame::FatalOnRefusal({ "CS graph builds", Frame::Executor::Preparation, org::async::TaskDispatch::Cpu });
		// The recipe check reads the schedule on the build thread and takes it at the attach.
		auto* host = a_desc.host;
		a_desc.afterBuild = [host](std::uint32_t a_epoch, org::RenderGraph& a_graph) {
			if (!Frame::Recipes::Traced(a_epoch))
				return;
			if (auto trace = Frame::Recipes::TraceEpochGraph(a_graph, a_epoch)) {
				Frame::Recipes::Accept(a_epoch, trace);
				(void)org::services::DeferToAttach([host, a_epoch, trace = std::move(trace)]() mutable {
					Frame::Recipes::NoteTrace(a_epoch, host->BuildGeneration(a_epoch), std::move(trace));
				});
			}
		};
		a_desc.isSteadyState = [] { return steadyBuilds = CensusWindow::Current() == CensusWindow::Kind::World; };
		a_desc.steadyStateName = "first world frame";
		a_desc.observer = &Observer();
		a_desc.log = [](org::services::BuildLogLevel a_level, std::string_view a_line) {
			if (a_level != org::services::BuildLogLevel::Info)
				Diagnostics::History::Note(Diagnostics::History::Kind::Build, a_level == org::services::BuildLogLevel::Error ? "error" : "warning", a_line);
			switch (a_level) {
			case org::services::BuildLogLevel::Info:
				logger::info("{}", a_line);
				break;
			case org::services::BuildLogLevel::Warning:
				logger::warn("{}", a_line);
				break;
			case org::services::BuildLogLevel::Error:
				logger::error("{}", a_line);
				break;
			}
		};
		return std::make_unique<BuildManager>(std::move(a_desc));
	}

	namespace Builds
	{
		bool Steady() { return steadyBuilds; }

		namespace
		{
			BuildManager* Manager()
			{
				auto& runtime = RenderGraphRuntime::Get();
				return runtime.IsActive() ? runtime.Builds() : nullptr;
			}
		}

		namespace
		{
			org::services::host::BuildRequests& Requests()
			{
				static org::services::host::BuildRequests s_requests([] {
					org::services::host::BuildRequests::Desc desc;
					desc.hooks = MakeHostHooks();
					desc.builds = [] { return Manager(); };
					desc.inAdoptionPoint = [] { return Frame::Boundary::InAdoptionPoint(); };
					// A structural request inside the frame on the render thread is a late change, counted here once (a
					// registration's own Change covers the requests it makes).
					desc.lateChange = [](std::string_view a_why, const std::source_location& a_where) -> std::shared_ptr<void> {
						return std::make_shared<Frame::Boundary::Change>(a_why, "structural rebuild", a_where);
					};
					return desc;
				}());
				return s_requests;
			}
		}

		void Ask(Wanted a_wanted, std::string_view a_why, const std::source_location& a_where)
		{
			std::string wanted = "every epoch";
			if (!a_wanted.all) {
				wanted = fmt::format("the users of {} resources", a_wanted.ids.size());
				for (const auto epoch : a_wanted.epochs)
					wanted += fmt::format(", epoch {}", epoch);
			}
			Diagnostics::History::Note(Diagnostics::History::Kind::Build, "asked", fmt::format("{}: {}", a_why, wanted));
			Requests().Ask(std::move(a_wanted), a_why, a_where);
		}

		void IssueAdoptionRequests()
		{
			Requests().IssueAdoptionRequests();
		}

		bool Defer(std::function<void()> a_attached, std::function<void(const std::string&)> a_failed)
		{
			return org::services::DeferToAttach(std::move(a_attached), std::move(a_failed));
		}

		bool DeferStaged(std::function<void()> a_staged)
		{
			return org::services::DeferToStaging(std::move(a_staged));
		}

		std::shared_ptr<const void> Input()
		{
			return Requests().Input();
		}
	}
}

