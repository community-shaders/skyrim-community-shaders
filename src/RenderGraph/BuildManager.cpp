#include "RenderGraph/BuildManager.h"

#include "Diagnostics/History/History.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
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
				Diagnostics::History::Note(Diagnostics::History::Kind::Build, "refused", fmt::format("{}: {}", SiteName(a_site), a_reason));
			}

		private:
			static std::string_view SiteName(org::services::BuildRefusalSite a_site)
			{
				switch (a_site) {
				case org::services::BuildRefusalSite::Staging:
					return "staging";
				case org::services::BuildRefusalSite::StagedSet:
					break;
				}
				return "revision";
			}
		};

		bool steadyBuilds = false;  // set at a frame's end, on the owner thread

		BoundaryObserver& Observer()
		{
			static BoundaryObserver observer;
			return observer;
		}
	}

	std::unique_ptr<BuildManager> MakeBuildManager(BuildManager::Desc a_desc)
	{
		// One build at a time, in request order.
		a_desc.scheduler = &Frame::SharedExecutor();
		a_desc.lane = Frame::FatalOnRefusal({ "CS graph builds", Frame::Executor::Preparation, org::async::TaskDispatch::Cpu });
		auto* host = a_desc.host;
		a_desc.afterBuild = [host](std::uint32_t a_epoch, org::RenderGraph& a_graph) {
			if (!Frame::Recipes::Traced(a_epoch))
				return;
			if (auto trace = Frame::Recipes::TraceEpochGraph(a_graph, a_epoch)) {
				(void)org::services::DeferToAttach([host, a_epoch, trace = std::move(trace)]() mutable {
					Frame::Recipes::NoteTrace(a_epoch, host->BuildGeneration(a_epoch), std::move(trace));
				});
			}
		};
		// Asked at each frame's end, so the first present ends the setup.
		a_desc.isSteadyState = [] { return steadyBuilds = true; };
		a_desc.steadyStateName = "first present";
		a_desc.observer = &Observer();
		a_desc.log = [](org::services::BuildLogLevel a_level, std::string_view a_line) {
			if (a_level != org::services::BuildLogLevel::Info)
				Diagnostics::History::Note(Diagnostics::History::Kind::Build, a_level == org::services::BuildLogLevel::Error ? "error" : "warning", a_line);
			LogAt(a_level, a_line);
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

			org::services::host::BuildRequests& Requests()
			{
				static org::services::host::BuildRequests s_requests([] {
					org::services::host::BuildRequests::Desc desc;
					desc.hooks = MakeHostHooks();
					desc.builds = [] { return Manager(); };
					desc.inAdoptionPoint = [] { return Frame::Boundary::InAdoptionPoint(); };
					// Counted once here: a registration's own Change covers the requests it makes.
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
