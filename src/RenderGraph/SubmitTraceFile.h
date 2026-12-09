#pragma once

// CS_SUBMIT_TRACE=<file>: BasicRHI's submission trace (rhi::submittrace), written to that file as it arrives. One line per
// entry, fields separated by '|':
//   P|<ns per GPU tick>|<QueryPerformanceCounter ticks per second>   once, before the first GPU time
//   T|<timeline index>|<name>                                          the timelines named so far, once
//   R|<serial>|<kind>|<queue family>|<queue index>|<thread>|<cpu begin>|<cpu end>|<list names, ';'>|<waits t:v ';'>|<signals>|
//     <census labels, ';'>|<per list draws/dispatches/copies/render passes/barrier calls/image barriers, ';'>
//     (labels and counts only with the command census on: CS_RHI_CENSUS)
//   G|<serial>|<gpu begin>|<gpu end>|<marks, ';'>                      when R <serial> ran on the GPU (device ticks); list i
//                                                                      ran from mark i to mark i + 1
//   C|<gpu ticks>|<cpu ticks>|<deviation ns>                           a GPU clock sample against the CPU clock
//   F|<cpu ticks>                                                      a present (Drain's call)
// kind: 0 submit, 1 present relay, 2 present, 3 acquire. The CPU times are QueryPerformanceCounter ticks.

namespace RenderGraph::SubmitTraceFile
{
	/** @brief Appends what the trace gathered since the last call, then an F line. Does nothing unless CS_SUBMIT_TRACE names a file. */
	void Drain();
}
