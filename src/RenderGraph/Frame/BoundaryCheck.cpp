#include "RenderGraph/Frame/BoundaryCheck.h"

#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"

#include <Resources/Resource.h>
#include <Resources/VersionedResource.h>

#include <cstdint>
#include <string>
#include <utility>

namespace RenderGraph::Frame::Boundary
{
	namespace
	{
		thread_local bool t_inBoundaryScope = false;
		thread_local std::string_view t_boundaryCaller;
		thread_local std::uint32_t t_boundaryChanges = 0;

		/** @brief The render owner, once a frame has begun: setup registers before the first Begin. */
		bool OnRenderThread()
		{
			return FrameClock::BeginFrame() > 0 && FrameAnchors::IsRenderOwner();
		}

		std::string_view CallerTag()
		{
			return t_boundaryCaller.empty() ? std::string_view("untagged") : t_boundaryCaller;
		}

		void OnAdoption(const org::VersionedResource&, const org::ResourceVersion& a_version) noexcept
		{
			// A new resource's first version replaces nothing a recording bound.
			if (t_inBoundaryScope || a_version.number == 1 || !OnRenderThread())
				return;
			try {
				const auto name = a_version.resource ? a_version.resource->GetName() : std::string();
				Driver::NoteTapError(Driver::TapError::OutsideAdoption, SegmentId::Count,
					fmt::format("{} took version {} outside the frame's adoption point (caller {})", name.empty() ? "(unnamed)" : name, a_version.number, CallerTag()));
			} catch (...) {
			}
		}

		void NoteLateChange(std::string_view a_what, std::string_view a_caller, const std::source_location& a_where)
		{
			if (t_inBoundaryScope || !OnRenderThread())
				return;
			Driver::NoteTapError(Driver::TapError::LateChange, SegmentId::Count,
				fmt::format("{} {} at {} came inside the frame, outside its adoption point; registrations and structural build requests are made only there",
					a_caller, a_what, Driver::SiteOf(a_where)),
				a_where);
		}
	}

	bool InAdoptionPoint()
	{
		return t_inBoundaryScope;
	}

	Scope::Scope() :
		outer(std::exchange(t_inBoundaryScope, true))
	{}

	Scope::~Scope()
	{
		t_inBoundaryScope = outer;
	}

	Caller::Caller(std::string_view a_tag) :
		outer(std::exchange(t_boundaryCaller, a_tag))
	{}

	Caller::~Caller()
	{
		t_boundaryCaller = outer;
	}

	Change::Change(std::string_view a_what, std::string_view a_caller, const std::source_location& a_where)
	{
		// Before the call, so a tap error that does not stop the game leaves the scope balanced.
		if (t_boundaryChanges++ == 0)
			NoteLateChange(a_what, a_caller, a_where);
	}

	Change::~Change()
	{
		--t_boundaryChanges;
	}

	void Install()
	{
		org::VersionedResource::SetAdoptionObserver(&OnAdoption);
		logger::info(
			"[ORG] boundary: versions adopted, builds attached, clients registered and builds requested inside the frame, outside its "
			"adoption point, are tap errors");
	}

	void NoteAttach(std::string_view a_epoch)
	{
		if (t_inBoundaryScope || !OnRenderThread())
			return;
		Driver::NoteTapError(Driver::TapError::OutsideAdoption, SegmentId::Count,
			fmt::format("a build of {} at {} attached outside the frame's adoption point", a_epoch, CallerTag()));
	}
}
