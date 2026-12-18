#pragma once

// Profiling zones for DCLF and the code it drives: BasicTelemetry's tally zones (BT_TALLY_ZONE), so a telemetry phase's
// capture holds DCLF's CPU time by scope and thread in any build, at one relaxed load on top of Tracy outside a phase.
// Use DCLF_ZONE("CS.DCLF.Name") and DCLF_ZONE_NAMED(variable, "CS.DCLF.Name", true). The name must be a string literal,
// since the callsite keeps a view of it.

#include <BasicTelemetry/Tracy.h>

#define DCLF_ZONE(a_name) BT_TALLY_ZONE(a_name)
#define DCLF_ZONE_NAMED(a_variable, a_name, a_active) BT_TALLY_ZONE_NAMED(a_variable, a_name, a_active)
