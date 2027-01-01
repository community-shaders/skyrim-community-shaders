#pragma once

// Profiling zones for DCLF and the code it drives, in any build: a telemetry phase's capture holds their CPU time by scope and thread.
// The name must be a string literal ("CS.DCLF.Name"), since the callsite keeps a view of it.

#include <BasicTelemetry/Tracy.h>

#define DCLF_ZONE(a_name) BT_TALLY_ZONE(a_name)
#define DCLF_ZONE_NAMED(a_variable, a_name, a_active) BT_TALLY_ZONE_NAMED(a_variable, a_name, a_active)
