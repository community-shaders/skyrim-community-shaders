#pragma once

#include <BasicTelemetry/UProfWindow.h>

/// AMD uProf profiling windows (BasicTelemetry's UProfWindow.h): CS_UPROF_WINDOW=<zone>[,<zone>...] names the zones that
/// open one. Not in Release builds; there Install does nothing, so no zone opens the window.
namespace UProfWindow
{
	/// Reads CS_UPROF_WINDOW and, when it names a zone, installs BasicTelemetry's window with the log as its sink.
	void Install();

	/// A named window around a CS zone. Name it as the Tracy zone it sits beside.
	using Scope = basic_telemetry::uprof::Window;
}
