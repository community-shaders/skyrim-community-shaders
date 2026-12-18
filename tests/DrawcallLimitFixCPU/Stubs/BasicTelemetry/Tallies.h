#pragma once

// DCLF's zones (Utils/Zones.h) without the telemetry behind them.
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
