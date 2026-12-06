#pragma once

#include <string_view>

/// AMD uProf profiling windows: profiling runs only while a named zone is open.
///
/// CS_UPROF_WINDOW=<zone>[,<zone>...] names the zones. A BasicTelemetry scope (BT_ZONE_SCOPE, the render graph's zones) with
/// one of those names opens the window, as does a UProfWindow::Scope placed in CS code with that name. The window is
/// process-wide: profiling resumes when the first named zone on any thread opens and pauses when the last one closes.
///
/// It speaks uProf's profile-control protocol (a shared slot per collection and two named events), as uProf's own
/// AMDProfileController does, but finds a collection attached with --pid too. The collection must start paused
/// (AMDuProfCLI collect --start-paused) to listen; until one runs, the window does nothing. Resume and pause are requests
/// the profiler acts on a little later, so a window should span a frame region, not a zone of a few microseconds.
/// CS_UPROF_STRICT=1 makes each wait until the profiler has acted.
///
/// Not in Release builds; there these do nothing.
namespace UProfWindow
{
	/// Reads the switches and, when CS_UPROF_WINDOW names a zone, hooks BasicTelemetry's scopes.
	void Install();

	/// Opens the window when a_name is one of CS_UPROF_WINDOW's zones; returns whether it did.
	bool Enter(std::string_view a_name) noexcept;

	/// Closes a window that Enter opened.
	void Leave() noexcept;

	/// A named window around a CS zone. Name it as the Tracy zone it sits beside.
	class Scope
	{
	public:
		explicit Scope(std::string_view a_name) noexcept :
			entered(Enter(a_name)) {}
		~Scope()
		{
			if (entered)
				Leave();
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		bool entered;
	};
}
