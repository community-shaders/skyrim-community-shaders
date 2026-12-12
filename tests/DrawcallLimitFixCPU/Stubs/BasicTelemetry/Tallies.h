#pragma once

// DCLF's zones (Diagnostics/Zones.h) without the telemetry behind them.
namespace basic_telemetry
{
	struct Callsite
	{
		Callsite(const char*) {}
	};
	struct TallyScope
	{
		TallyScope(const Callsite&) {}
	};
}
